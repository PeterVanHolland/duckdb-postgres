#include "duckdb.hpp"

#include "dbconnector/defer.hpp"

#include "duckdb/main/client_context.hpp"
#include "duckdb/parser/parsed_data/create_table_function_info.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/transaction/meta_transaction.hpp"
#include "postgres_column_check.hpp"
#include "postgres_parameters.hpp"
#include "postgres_prepared_statement.hpp"
#include "postgres_type_oids.hpp"
#include "postgres_scanner.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/main/attached_database.hpp"
#include "storage/postgres_catalog.hpp"
#include "storage/postgres_schema_entry.hpp"
#include "storage/postgres_table_entry.hpp"
#include "storage/postgres_transaction.hpp"

namespace duckdb {

static bool ExtractFlag(TableFunctionBindInput &input, const string &name, bool default_val) {
	auto it = input.named_parameters.find(Identifier(name));
	if (it != input.named_parameters.end()) {
		Value &bool_val = it->second;
		if (!bool_val.IsNull()) {
			return BooleanValue::Get(bool_val);
		}
	}
	return default_val;
}

static void RegisterDatabaseAccess(ClientContext &context, TableFunctionBindInput &input, PostgresCatalog &catalog) {
	// "modifies_database" is set for queries and statements that are executed remotely in place of DuckDB queries /
	// statements - arbitrary postgres_query / postgres_execute calls are not registered, as their prepared Postgres
	// statements are reused across executions, and it is unknown whether they write to the database
	auto it = input.named_parameters.find(Identifier("modifies_database"));
	if (!input.binder || it == input.named_parameters.end() || it->second.IsNull()) {
		return;
	}
	// let DuckDB check the transaction (e.g. that a read-only transaction does not write, or that a transaction only
	// writes to a single database), and rebind prepared statements when the catalog may have changed
	auto &properties = input.binder->GetStatementProperties();
	properties.RegisterDBRead(catalog, context);
	if (BooleanValue::Get(it->second)) {
		properties.RegisterDBModify(catalog, context, DatabaseModificationType::UPDATE_DATA);
	}
}

static unique_ptr<FunctionData> BindDML(ClientContext &context, TableFunctionBindInput &input,
                                        vector<LogicalType> &return_types, vector<Identifier> &names,
                                        PostgresCatalog &catalog, PostgresConnection &con,
                                        vector<string> preliminary_queries, std::string sql, bool use_transaction,
                                        uint64_t pinned_connection_id, PostgresParameters params,
                                        unique_ptr<PostgresPreparedStatement> prepared_statement) {
	// The statement returns no result columns: it's a command (DDL, or DML without RETURNING).
	// Instead of failing, run it as a command and return a single-row Success result. We reuse
	// the prepare/describe just done — no extra round-trip — and defer execution to
	// InitGlobalState (execution time, not bind, so EXPLAIN does not run it).
	auto result = make_uniq<PostgresBindData>(context, catalog.GetName());
	result->command_only = true;
	result->clear_catalog_cache = ExtractFlag(input, "clear_catalog_cache", false);
	result->pinned_connection_id = pinned_connection_id;
	if (ExtractFlag(input, "suppress_dml_output", false)) {
		// This invocation wraps a command with no result set (DDL, or DML without RETURNING). Tell the
		// binder via the return-type modifier so that when this is routed through CONNECT the outer
		// statement is reported as NOTHING and displays like a native command (no spurious result table).
		input.table_function.call_return_type = StatementReturnType::NOTHING;
	} else if (ExtractFlag(input, "return_changed_rows", false)) {
		// The command is a DML statement that is executed remotely in place of a DuckDB statement - report the
		// number of changed rows, like DuckDB reports them for its own DML statements
		input.table_function.call_return_type = StatementReturnType::CHANGED_ROWS;
	}
	return_types.emplace_back(LogicalType::BIGINT);
	names.emplace_back(Identifier("rowcount"));
	result->dsn = con.GetDSN();
	result->types = return_types;
	result->names.emplace_back(names[0].GetIdentifierName());
	result->read_only = false;
	result->preliminary_queries = std::move(preliminary_queries);
	result->sql = std::move(sql);
	result->params = std::move(params);
	result->use_transaction = use_transaction;
	result->prepared_statement = std::move(prepared_statement);
	PostgresScanFunction::PrepareBind(catalog.GetPostgresVersion(), context, *result, 0, catalog);
	RegisterDatabaseAccess(context, input, catalog);
	return std::move(result);
}

static PostgresQueryMode ResolveQueryMode(ClientContext &context, TableFunctionBindInput &input,
                                          const vector<Value> &params) {
	auto it = input.named_parameters.find(Identifier("query_mode"));
	if (it != input.named_parameters.end()) {
		Value &str_val = it->second;
		if (!str_val.IsNull()) {
			if (str_val.type().id() != LogicalTypeId::VARCHAR) {
				throw BinderException("Invalid non-VARCHAR 'query_mode' parameter specified");
			}
			PostgresQueryMode mode = PostgresUtils::ExtractQueryMode(str_val);
			if (mode != PostgresQueryMode::AUTO) {
				return mode;
			}
		}
	}
	PostgresQueryMode mode = PostgresUtils::ExtractQueryMode(context);
	if (mode != PostgresQueryMode::AUTO) {
		return mode;
	}
	if (PostgresUtils::ExtractUseTextProtocol(context)) {
		return PostgresQueryMode::PLAIN_QUERY_TEXT;
	}
	if (params.size() > 0) {
		return PostgresQueryMode::PLAIN_QUERY_BINARY;
	}
	return PostgresQueryMode::AUTO;
}

static string StripTrailingSemicolon(string sql) {
	StringUtil::RTrim(sql);
	while (!sql.empty() && sql.back() == ';') {
		sql = sql.substr(0, sql.size() - 1);
		StringUtil::RTrim(sql);
	}
	return sql;
}

static vector<Value> ExtractParams(TableFunctionBindInput &input) {
	auto params_it = input.named_parameters.find("params");
	if (params_it != input.named_parameters.end()) {
		Value &struct_val = params_it->second;
		if (struct_val.IsNull()) {
			throw BinderException("Parameters to postgres_query cannot be NULL");
		}
		if (struct_val.type().id() != LogicalTypeId::STRUCT && struct_val.type().id() != LogicalTypeId::TUPLE) {
			throw BinderException("Query parameters must be specified in a STRUCT");
		}
		return StructValue::GetChildren(struct_val);
	}
	return vector<Value>();
}

static vector<string> ExtractPreliminaryQueries(TableFunctionBindInput &input) {
	vector<string> queries;
	auto it = input.named_parameters.find("preliminary_queries");
	if (it != input.named_parameters.end()) {
		Value &list_val = it->second;
		if (list_val.IsNull()) {
			throw BinderException("Specified preliminary queries LIST must be not NULL");
		}
		if (list_val.type().id() != LogicalTypeId::LIST) {
			throw BinderException("Preliminary queries must be specified in a LIST");
		}
		for (const Value &val : ListValue::GetChildren(list_val)) {
			if (val.IsNull()) {
				throw BinderException("All preliminary queries must be not NULL");
			}
			if (val.type().id() != LogicalTypeId::VARCHAR) {
				throw BinderException("All preliminary queries must be of type VARCHAR");
			}
			queries.push_back(StringValue::Get(val));
		}
	}
	return queries;
}

//! The types that the caller expects for the result columns
static vector<LogicalType> ExtractResultTypes(TableFunctionBindInput &input) {
	vector<LogicalType> types;
	auto it = input.named_parameters.find("result_types");
	if (it == input.named_parameters.end() || it->second.IsNull()) {
		return types;
	}
	if (it->second.type().id() != LogicalTypeId::STRUCT) {
		throw BinderException("Result types must be specified in a STRUCT");
	}
	for (auto &child : StructType::GetChildTypes(it->second.type())) {
		types.push_back(child.second);
	}
	return types;
}

static uint64_t ExtractPinnedConnId(TableFunctionBindInput &input) {
	uint64_t pinned_connection_id = 0;
	auto conn_it = input.named_parameters.find("connection");
	if (conn_it != input.named_parameters.end()) {
		Value &conn_val = conn_it->second;
		if (conn_val.IsNull()) {
			throw BinderException("Specified connection must be not null");
		}
		pinned_connection_id = UBigIntValue::Get(conn_val);
	}
	return pinned_connection_id;
}

static PostgresReadProtocol GetReadProtocol(ClientContext &context, PostgresCatalog &catalog,
                                            PostgresQueryMode query_mode) {
	return catalog.GetReadProtocol(query_mode, PostgresUtils::ExtractUseTextProtocol(context));
}

//! Whether the result will be read with a binary COPY, which runs the query text and never executes the prepared
//! statement. PostgresScanFunction::PrepareBind resolves the protocol of the scan from the same inputs.
static bool ReadsWithBinaryCopy(ClientContext &context, PostgresCatalog &catalog, PostgresQueryMode query_mode,
                                const vector<Value> &params) {
	// a COPY cannot pass parameters, a read with parameters executes the prepared statement
	return params.empty() && GetReadProtocol(context, catalog, query_mode) == PostgresReadProtocol::COPY_BINARY;
}

//! Whether the query can write the casts to VARCHAR that a value of the type is read through
static bool CanWriteVarcharCasts(const LogicalType &type, const PostgresType &postgres_type) {
	string cast;
	return PostgresUtils::TryWriteVarcharCasts(string(), type, postgres_type, cast);
}

//! Whether a row or a composite reads a value of this type, which has the OID of its column or field. A type that the
//! scanner does not know by its OID was found by its name, the kind of type that Postgres has to have under the OID is
//! collected as a check. A "char" is marked for a cast where the statement can write one
static bool ReadsValueInRow(idx_t type_oid, const LogicalType &type, PostgresType &postgres_type,
                            vector<string> &type_checks, bool writes_casts) {
	if (postgres_type.info == PostgresTypeAnnotation::CAST_TO_VARCHAR) {
		return true;
	}
	// the value or the elements of a list
	const_reference<LogicalType> value_type = type;
	reference<PostgresType> value_postgres_type = postgres_type;
	idx_t dimensions = 0;
	while (value_type.get().id() == LogicalTypeId::LIST &&
	       value_postgres_type.get().info == PostgresTypeAnnotation::STANDARD &&
	       value_postgres_type.get().children.size() == 1) {
		value_type = ListType::GetChildType(value_type.get());
		value_postgres_type = value_postgres_type.get().children[0];
		dimensions++;
	}
	switch (type_oid) {
	case CHAROID:
	case CHARARRAYOID:
		// the reader strips the space of a "char" like the padding of a CHAR(n). Postgres casts it and a list of one
		// dimension to its text, where the statement cannot write the cast it is read without the strip
		value_postgres_type.get().info = writes_casts && dimensions <= 1 ? PostgresTypeAnnotation::CAST_TO_VARCHAR
		                                                                 : PostgresTypeAnnotation::STANDARD;
		return true;
	case BYTEAARRAYOID:
	case OIDOID:
	case OIDARRAYOID:
	case POINTOID:
	case POINTARRAYOID:
	case LSEGOID:
	case PATHOID:
	case BOXOID:
	case POLYGONOID:
	case LINEOID:
	case CIRCLEOID:
		// builtin types that PostgresOidToName does not list, without the lists that the reader cannot read
		return true;
	default:
		break;
	}
	if (PostgresUtils::PostgresOidToName(type_oid) != "unsupported_type") {
		return true;
	}
	auto &fields = value_postgres_type.get().children;
	// the kind of type that Postgres has to have under the OID, any for a list that is cast as a whole
	string kind = "NULL";
	if (value_postgres_type.get().info == PostgresTypeAnnotation::CAST_TO_VARCHAR) {
		if (type_oid == 0 || dimensions != 1) {
			return false;
		}
	} else if (type_oid == 0 || value_postgres_type.get().info != PostgresTypeAnnotation::STANDARD) {
		return false;
	} else if (value_type.get().id() == LogicalTypeId::ENUM) {
		kind = "'e'";
	} else if (value_type.get().id() == LogicalTypeId::GEOMETRY) {
		kind = "'b'";
	} else if (value_type.get().id() == LogicalTypeId::STRUCT) {
		auto &field_types = StructType::GetChildTypes(value_type.get());
		if (fields.size() != field_types.size()) {
			return false;
		}
		// a composite that was created through DuckDB has no OID, its fields have the types of its statement
		bool created = value_postgres_type.get().oid == 0;
		for (idx_t f = 0; f < fields.size(); f++) {
			if (created && fields[f].oid == 0) {
				continue;
			}
			// the fields of the composites of a list cannot be cast
			if (!ReadsValueInRow(fields[f].oid, field_types[f].second, fields[f], type_checks,
			                     writes_casts && dimensions == 0)) {
				return false;
			}
		}
		kind = "'c'";
	} else {
		return false;
	}
	type_checks.push_back(StringUtil::Format("('%llu'::pg_catalog.oid, %s::pg_catalog.\"char\", %s)", type_oid, kind,
	                                         dimensions > 0 ? "true" : "false"));
	return true;
}

//! Whether Postgres has each OID as the kind of type of its check, or as the array type of that kind. An ENUM and a
//! composite of the type cache were found by their names, only the value of such a type is a label or a record whose
//! fields the reader checks. Only an array type is cast to a list
static bool HasRowTypes(ClientContext &context, PostgresConnection &con, const vector<string> &type_checks) {
	// user operators can change the comparisons
	string query = R"(
SELECT pg_catalog.count(*)
FROM (VALUES ${CHECKS}) AS expected(oid, kind, list)
JOIN pg_catalog.pg_type ON CASE WHEN list THEN typarray ELSE pg_type.oid END OPERATOR(pg_catalog.=) expected.oid
    AND (kind IS NULL OR typtype OPERATOR(pg_catalog.=) kind);
)";
	auto result = con.Query(context, StringUtil::Replace(query, "${CHECKS}", StringUtil::Join(type_checks, ", ")));
	return NumericCast<idx_t>(result->GetInt64(0, 0)) == type_checks.size();
}

//! Whether a result whose type was found by its name is read as that type, see ReadsValueInRow
static bool ReadsResultByName(ClientContext &context, PostgresConnection &con, Oid oid, const LogicalType &type,
                              PostgresType &postgres_type, bool writes_casts) {
	vector<string> type_checks;
	return ReadsValueInRow(oid, type, postgres_type, type_checks, writes_casts) &&
	       (type_checks.empty() || HasRowTypes(context, con, type_checks));
}

//! Binds the row of a table with the cached types of its columns, returns whether it is bound
static bool TryBindTableRowType(ClientContext &context, PostgresConnection &con, PostgresSchemaEntry &schema,
                                const PostgresTypeData &row_type_data, Oid row_oid, const LogicalType &row_type,
                                bool writes_casts, LogicalType &type, PostgresType &postgres_type) {
	auto entry = schema.GetCachedTable(row_type_data.type_name);
	// the catalog finds a name in any case, the row type of a table has the name of its table
	if (!entry || entry->name.GetIdentifierName() != row_type_data.type_name ||
	    schema.name.GetIdentifierName() != row_type_data.type_schema) {
		return false;
	}
	auto &table = entry->Cast<PostgresTableEntry>();
	child_list_t<LogicalType> columns;
	for (auto &column : table.GetColumns().Logical()) {
		columns.emplace_back(column.GetName(), column.GetType());
	}
	// the expected type can spell a field in another case, the casts are written with the names of the columns
	auto columns_type = LogicalType::STRUCT(std::move(columns));
	if (columns_type != row_type) {
		return false;
	}
	auto &type_oids = table.postgres_type_oids;
	if (type_oids.size() != table.postgres_types.size()) {
		return false;
	}
	PostgresType row;
	row.oid = row_oid;
	row.children = table.postgres_types;
	vector<string> type_checks;
	for (idx_t c = 0; c < type_oids.size(); c++) {
		row.children[c].oid = type_oids[c];
		if (!ReadsValueInRow(type_oids[c], StructType::GetChildType(row_type, c), row.children[c], type_checks,
		                     writes_casts)) {
			return false;
		}
	}
	if (!type_checks.empty() && !HasRowTypes(context, con, type_checks)) {
		return false;
	}
	postgres_type = std::move(row);
	type = std::move(columns_type);
	return true;
}

//! The names of the result types whose OID is not known and that the caller expects as a nested type
static unordered_map<Oid, PostgresTypeData> GetResultTypeNames(ClientContext &context, PostgresConnection &con,
                                                               PGresult *describe_prepared,
                                                               const vector<LogicalType> &result_types) {
	unordered_map<Oid, PostgresTypeData> type_names;
	string oids;
	for (idx_t c = 0; c < result_types.size() && c < NumericCast<idx_t>(PQnfields(describe_prepared)); c++) {
		auto oid = PQftype(describe_prepared, c);
		if (result_types[c].IsNested() && PostgresUtils::PostgresOidToName(oid) == "unsupported_type" &&
		    type_names.emplace(oid, PostgresTypeData()).second) {
			oids += (oids.empty() ? "" : ", ") + to_string(oid);
		}
	}
	if (oids.empty()) {
		return type_names;
	}
	string query = R"(
SELECT pg_type.oid, typname, nspname
FROM pg_type
JOIN pg_namespace ON pg_type.typnamespace = pg_namespace.oid
WHERE pg_type.oid IN (${OIDS});
)";
	auto result = con.Query(context, StringUtil::Replace(query, "${OIDS}", oids));
	for (idx_t row = 0; row < result->Count(); row++) {
		auto &type_data = type_names[NumericCast<Oid>(result->GetInt64(row, 0))];
		type_data.type_name = result->GetString(row, 1);
		type_data.type_schema = result->GetString(row, 2);
	}
	return type_names;
}

static unique_ptr<FunctionData> PGQueryBind(ClientContext &context, TableFunctionBindInput &input,
                                            vector<LogicalType> &return_types, vector<Identifier> &names) {
	if (input.inputs[0].IsNull() || input.inputs[1].IsNull()) {
		throw BinderException("Parameters to postgres_query cannot be NULL");
	}

	auto db_name = input.inputs[0].GetValue<string>();
	auto &catalog = PostgresUtils::GetCatalogByName(context, db_name);
	auto input_sql = input.inputs[1].GetValue<string>();
	auto sql = StripTrailingSemicolon(std::move(input_sql));
	bool use_transaction = ExtractFlag(input, "use_transaction", true);
	vector<Value> param_values = ExtractParams(input);
	vector<string> preliminary_queries = ExtractPreliminaryQueries(input);
	uint64_t pinned_connection_id = ExtractPinnedConnId(input);

	optional_ptr<PostgresConnection> con_ptr = nullptr;
	optional_ptr<PostgresTransaction> transaction_ptr = nullptr;
	PostgresPoolConnection pinned_connection;
	uint64_t pool_connection_id = 0;

	if (pinned_connection_id > 0) {
		pinned_connection = catalog.GetConnectionPool().UnpinConnection(pinned_connection_id);
		PostgresConnection &conn = pinned_connection.GetConnection();
		con_ptr = &conn;
		pool_connection_id = pinned_connection.Id();
	} else {
		auto &transaction = Transaction::Get(context, catalog).Cast<PostgresTransaction>();
		if (use_transaction) {
			con_ptr = &transaction.GetConnection(context);
			transaction_ptr = &transaction;
		} else {
			con_ptr = &transaction.GetConnectionWithoutTransaction();
		}
		pool_connection_id = transaction.GetPoolConnectionId();
	}

	auto deferred_pin = dbconnector::Defer([&pinned_connection] {
		if (!pinned_connection) {
			return;
		}
		try {
			pinned_connection.PinBack();
		} catch (...) {
			// suppress
		}
	});

	PostgresConnection &con = *con_ptr;

	// the columns that a query that is pushed down was written for
	unique_ptr<PostgresColumnCheck> column_check;
	if (pinned_connection_id == 0 && use_transaction) {
		column_check = Transaction::Get(context, catalog).Cast<PostgresTransaction>().TakeColumnCheck(sql);
	}

	if (!ExtractFlag(input, "prepare", true)) {
		if (param_values.size() > 0) {
			throw BinderException("query parameters cannot be used with 'prepare=FALSE'");
		}
		if (column_check) {
			column_check->Run(context, con);
		}
		return BindDML(context, input, return_types, names, catalog, con, std::move(preliminary_queries),
		               std::move(sql), use_transaction, pinned_connection_id, PostgresParameters(), nullptr);
	}

	auto query_mode = ResolveQueryMode(context, input, param_values);
	// prepare execution of the query to figure out the result types and names. The Parse can wait for a lock on a
	// relation of the query, the waits stop when the query is interrupted
	unique_ptr<PostgresPreparedStatement> prepared;
	// the statement is closed when the bind fails or is interrupted before the bind data takes it
	auto deferred_close = dbconnector::Defer([&prepared, &con] {
		if (!prepared) {
			return;
		}
		try {
			prepared->Destroy(con);
		} catch (...) {
			// suppress
		}
	});
	// COPY does not execute the statement, so it is only needed for the description: use the unnamed statement, which
	// needs no Close
	string stmt_name = ReadsWithBinaryCopy(context, catalog, query_mode, param_values)
	                       ? string()
	                       : PostgresPreparedStatement::GenerateName();
	// the checked columns are described first: when their types have changed the query itself can be invalid
	vector<PostgresDescribeCommand> commands;
	if (column_check) {
		commands = column_check->GetCommands();
	}
	commands.emplace_back(stmt_name, sql);
	con.PrepareAndDescribe(context, commands);
	auto &command = commands.back();
	auto take_prepared = [&]() {
		PGresult *prepare_result = nullptr;
		if (command.prepare_result) {
			std::swap(prepare_result, command.prepare_result->res);
		}
		prepared =
		    make_uniq<PostgresPreparedStatement>(con.GetConn(), pool_connection_id, stmt_name, sql, prepare_result);
	};
	if (command.prepare_result && PQresultStatus(command.prepare_result->res) == PGRES_COMMAND_OK) {
		take_prepared();
	}
	if (column_check) {
		column_check->Verify(con, commands);
	}
	if (!prepared) {
		// reports the error
		take_prepared();
	}
	PGresult *describe_prepared = command.describe_result ? command.describe_result->res : nullptr;
	if (!describe_prepared || PQresultStatus(describe_prepared) != PGRES_COMMAND_OK) {
		auto extended_err = PostgresUtils::GetErrorMessage(describe_prepared, con.GetConn());
		throw BinderException(PostgresUtils::GetErrorInfo(describe_prepared),
		                      "Failed to describe prepared statement: " + extended_err);
	}
	int nparams = PQnparams(describe_prepared);
	if (nparams != param_values.size()) {
		throw BinderException("Incorrect number of parameters specified, expected: %d, actual: %zu", nparams,
		                      param_values.size());
	}
	vector<Oid> param_types;
	for (idx_t p = 0; p < nparams; p++) {
		Oid ptype = PQparamtype(describe_prepared, p);
		param_types.emplace_back(ptype);
	}
	int nfields = PQnfields(describe_prepared);
	if (nfields <= 0) {
		return BindDML(context, input, return_types, names, catalog, con, std::move(preliminary_queries),
		               std::move(sql), use_transaction, pinned_connection_id,
		               PostgresParameters(std::move(param_types), std::move(param_values)), std::move(prepared));
	}
	auto result = make_uniq<PostgresBindData>(context, catalog.GetName());
	result->pinned_connection_id = pinned_connection_id;
	auto type_config = PostgresTypeConfig::FromContext(context);
	auto result_types = ExtractResultTypes(input);
	unordered_map<Oid, PostgresTypeData> type_names;
	if (transaction_ptr && GetReadProtocol(context, catalog, query_mode) != PostgresReadProtocol::PLAIN_QUERY_TEXT) {
		type_names = GetResultTypeNames(context, con, describe_prepared, result_types);
	}
	// the cast of a field needs a projection, which reads the columns by their names from a statement that only reads
	identifier_set_t result_names;
	for (idx_t c = 0; c < nfields; c++) {
		result_names.insert(Identifier(PQfname(describe_prepared, c)));
	}
	bool writes_casts =
	    !ExtractFlag(input, "modifies_database", true) && result_names.size() == NumericCast<idx_t>(nfields);
	for (idx_t c = 0; c < nfields; c++) {
		auto oid = PQftype(describe_prepared, c);
		PostgresType postgres_type;
		postgres_type.oid = oid;
		PostgresTypeData type_data;
		type_data.instance_type = catalog.GetPostgresVersion().type_v;
		if (type_data.instance_type == PostgresInstanceType::REDSHIFT) {
			type_data.type_name = PostgresUtils::RedshiftOidToName(oid);
		}
		optional_ptr<PostgresSchemaEntry> schema_entry;
		auto type_name = type_names.find(oid);
		if (type_data.type_name.empty() && type_name != type_names.end()) {
			type_data.type_name = type_name->second.type_name;
			type_data.type_schema = type_name->second.type_schema;
			auto schema = catalog.GetSchema(context, Identifier(type_data.type_schema), OnEntryNotFound::RETURN_NULL);
			schema_entry = schema ? &schema->Cast<PostgresSchemaEntry>() : nullptr;
		}
		if (type_data.type_name.empty()) {
			type_data.type_name = PostgresUtils::PostgresOidToName(oid);
		}
		type_data.type_modifier = PQfmod(describe_prepared, c);
		auto converted_type =
		    PostgresUtils::TypeToLogicalType(&context, schema_entry, type_config, type_data, postgres_type);
		// the row of a cached table is bound with the types of its columns
		bool bound = schema_entry && c < result_types.size() &&
		             TryBindTableRowType(context, con, *schema_entry, type_data, oid, result_types[c], writes_casts,
		                                 converted_type, postgres_type);
		if (!type_data.type_schema.empty() &&
		    (c >= result_types.size() || converted_type != result_types[c] ||
		     (!bound && !ReadsResultByName(context, con, oid, converted_type, postgres_type, writes_casts)) ||
		     !CanWriteVarcharCasts(converted_type, postgres_type))) {
			// a type that differs from the expected one, that is not read as its name found it or whose casts cannot
			// be written is cast from its text
			postgres_type = PostgresType();
			postgres_type.oid = oid;
			postgres_type.info = PostgresTypeAnnotation::CAST_TO_VARCHAR;
			converted_type = LogicalType::VARCHAR;
		}
		result->postgres_types.push_back(postgres_type);
		PostgresColumnType column_type;
		column_type.oid = PQftype(describe_prepared, c);
		column_type.type_modifier = type_data.type_modifier;
		result->postgres_column_types.push_back(column_type);
		return_types.emplace_back(converted_type);
		char *name_ptr = PQfname(describe_prepared, c);
		string name = name_ptr ? name_ptr : "unnamed";
		names.emplace_back(name);
	}
	PostgresUtils::DeduplicateColumns(names);

	// set up the bind data
	result->check_column_types = PostgresColumnCheck::IsEnabled(context);
	result->bind_transaction = MetaTransaction::Get(context).global_transaction_id;
	result->type_config = type_config;
	result->dsn = con.GetDSN();
	result->types = return_types;
	for (auto &nm : names) {
		result->names.emplace_back(nm.GetIdentifierName());
	}
	result->read_only = false;
	result->preliminary_queries = std::move(preliminary_queries);
	result->sql = std::move(sql);
	result->query_mode = query_mode;
	result->params = PostgresParameters(std::move(param_types), std::move(param_values));
	result->use_transaction = use_transaction;
	result->prepared_statement = std::move(prepared);
	result->clear_catalog_cache = ExtractFlag(input, "clear_catalog_cache", false);
	PostgresScanFunction::PrepareBind(catalog.GetPostgresVersion(), context, *result, 0, catalog);
	RegisterDatabaseAccess(context, input, catalog);
	return std::move(result);
}

static InsertionOrderPreservingMap<string> PostgresQueryToString(TableFunctionToStringInput &input) {
	D_ASSERT(input.bind_data);
	InsertionOrderPreservingMap<string> result;
	auto &bind_data = input.bind_data->Cast<PostgresBindData>();
	if (!bind_data.preliminary_queries.empty()) {
		result["Preliminary Queries"] = StringUtil::Join(bind_data.preliminary_queries, "\n");
	}
	result["SQL"] = bind_data.sql;
	return result;
}

static FunctionSignature PostgresQuerySignature(bool suppress_dml_output) {
	FunctionSignature signature;
	signature.AddParameter("database", LogicalType::VARCHAR)
	    .AddParameter("sql", LogicalType::VARCHAR)
	    .WithTypedKwargs("options", [&](TypedKwargs &options) {
		    options.Add("use_transaction", LogicalType::BOOLEAN).Add("params", LogicalType::ANY);
		    if (suppress_dml_output) {
			    options.Add("suppress_dml_output", LogicalType::BOOLEAN);
		    }
		    options.Add("prepare", LogicalType::BOOLEAN);
		    options.Add("query_mode", LogicalType::VARCHAR);
		    options.Add("connection", LogicalType::UBIGINT);
		    options.Add("preliminary_queries", LogicalType::LIST(LogicalType::VARCHAR));
		    options.Add("clear_catalog_cache", LogicalType::BOOLEAN);
		    options.Add("return_changed_rows", LogicalType::BOOLEAN);
		    options.Add("modifies_database", LogicalType::BOOLEAN);
		    options.Add("result_types", LogicalType::ANY);
	    });
	return signature;
}

PostgresQueryFunction::PostgresQueryFunction()
    : TableFunction("postgres_query", PostgresQuerySignature(true), nullptr, PGQueryBind) {
	PostgresScanFunction scan_function;
	init_global = scan_function.init_global;
	init_local = scan_function.init_local;
	function = scan_function.function;
	to_string = PostgresQueryToString;
	projection_pushdown = true;
	global_initialization = TableFunctionInitialization::INITIALIZE_ON_SCHEDULE;
}

PostgresExecuteFunction::PostgresExecuteFunction()
    : TableFunction("postgres_execute", PostgresQuerySignature(false), nullptr, PGQueryBind) {
	PostgresScanFunction scan_function;
	init_global = scan_function.init_global;
	init_local = scan_function.init_local;
	function = scan_function.function;
	projection_pushdown = true;
	global_initialization = TableFunctionInitialization::INITIALIZE_ON_SCHEDULE;
}
} // namespace duckdb
