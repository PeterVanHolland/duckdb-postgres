//===----------------------------------------------------------------------===//
//                         DuckDB
//
// postgres_sql_writer.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb.hpp"
#include "duckdb/common/case_insensitive_map.hpp"
#include "duckdb/common/optional_ptr.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/parser/parsed_expression.hpp"
#include "duckdb/parser/query_node.hpp"
#include "duckdb/parser/result_modifier.hpp"
#include "duckdb/parser/sql_statement.hpp"
#include "duckdb/parser/tableref.hpp"
#include "postgres_column_check.hpp"

namespace duckdb {
class BaseTableRef;
class AlterInfo;
class ColumnDefinition;
class CreateStatement;
struct CreateViewInfo;
struct DropInfo;
class DeleteQueryNode;
class ExpressionListRef;
class InsertQueryNode;
class MergeQueryNode;
class OnConflictInfo;
class UpdateQueryNode;
class UpdateSetInfo;
class CaseExpression;
class FunctionArgument;
class ColumnRefExpression;
class FunctionExpression;
class OperatorExpression;
class PostgresCatalog;
class RecursiveCTENode;
class SelectNode;
class SetOperationNode;
class StarExpression;
class SubqueryExpression;
class TableCatalogEntry;
class WindowExpression;

//! Thrown by the writer when a construct turns out not to be translatable once its types are known - the
//! query is then executed locally instead
class PostgresPushdownNotSupported : public std::exception {
public:
	explicit PostgresPushdownNotSupported(string reason_p) : reason(std::move(reason_p)) {
	}
	const char *what() const noexcept override {
		return reason.c_str();
	}

private:
	string reason;
};

//! A catalog entry that is modified by a statement, and has to be removed from the cache
struct PostgresCacheInvalidation {
	CatalogType type;
	string schema;
	string name;
	//! Remove all tables of the schema from the cache
	bool all_tables = false;
};

//! The result of serializing a query or statement for Postgres
struct PostgresWriterResult {
	//! Statements executed before the main statement (e.g. setting the session time zone)
	vector<string> preliminary_queries;
	//! The main statement, its result is returned to DuckDB
	string sql;
	//! Whether the main statement is a DML statement whose number of changed rows is the result
	bool changed_rows = false;
	//! Whether the result of the statement depends on the session time zone
	bool requires_time_zone = false;
	//! The cached catalog entries that are modified by the statement
	vector<PostgresCacheInvalidation> invalidations;
	//! The columns of the tables that the query was written for, their types are checked before it is executed
	unique_ptr<PostgresColumnCheck> column_check;
};

//! Serializes a parsed query tree into Postgres SQL.
//! This mirrors the structure of the DuckDB ToString() methods, with Postgres-specific differences
//! applied during serialization:
//! * identifiers are quoted using the spelling of the corresponding Postgres catalog entries
//!   (DuckDB identifiers are case-insensitive, quoted Postgres identifiers are not)
//! * base tables are always qualified with their Postgres schema
//! * functions and operators are remapped where semantics are identical under a different
//!   name or form (e.g. count_star() -> count(*), year(x) -> EXTRACT(YEAR FROM x), a / b -> float8 division)
//! * ORDER BY entries get an explicit NULLS FIRST / NULLS LAST
//! Constructs that cannot be serialized are rejected up-front by PostgresCapabilities - encountering
//! them here is an internal error.
class PostgresSQLWriter {
public:
	PostgresSQLWriter(ClientContext &context, PostgresCatalog &catalog);

	//! Serialize a query node - result_types are the types DuckDB itself binds the query to (if known)
	static PostgresWriterResult WriteQuery(ClientContext &context, PostgresCatalog &catalog, QueryNode &node,
	                                       optional_ptr<const vector<LogicalType>> result_types);

	//! Serialize a (DDL) statement
	static PostgresWriterResult WriteStatement(ClientContext &context, PostgresCatalog &catalog,
	                                           SQLStatement &statement);

	//! Call the callback for all base table references of the query that are not references to a CTE that is
	//! visible at their position
	static void EnumerateTables(QueryNode &node, const std::function<void(BaseTableRef &ref)> &callback);
	//! Qualify all base table references with the catalog name again (the optimizer strips it before
	//! pushdown), so that the query can be bound by DuckDB itself
	static void QualifyTables(QueryNode &node, const Identifier &catalog_name);

private:
	static PostgresWriterResult WriteQuery(ClientContext &context, PostgresCatalog &catalog, QueryNode &node,
	                                       optional_ptr<const vector<LogicalType>> result_types, bool has_signed_zeros);
	static PostgresWriterResult WriteStatement(ClientContext &context, PostgresCatalog &catalog,
	                                           SQLStatement &statement, bool has_signed_zeros);

	//! Collect the Postgres spelling of all identifiers referenced by the query
	void CollectNames(QueryNode &node);
	void CollectNames(TableRef &ref);
	void CollectNames(ParsedExpression &expr);
	//! Finds the types of all expressions when Postgres returns a DOUBLE PRECISION for a FLOAT in the statement
	void CollectTypes(QueryNode &node);
	//! Reads the types of the marked copies of these expressions in a plan
	void ReadTypes(LogicalOperator &plan, const vector<const_reference<ParsedExpression>> &expressions);
	//! Copies an expression, with its "parts" marked when their types are needed as well
	unique_ptr<ParsedExpression> CopyMarked(const ParsedExpression &expr,
	                                        vector<const_reference<ParsedExpression>> &parts) const;
	void AddCatalogName(const string &name);
	void AddCatalogColumnName(const string &name);
	void AddQueryName(const Identifier &name);
	optional_ptr<TableCatalogEntry> LookupTable(const BaseTableRef &ref);
	optional_ptr<TableCatalogEntry> LookupTable(const QualifiedName &qualified_name);
	void AddTableNames(TableCatalogEntry &table);
	void FindNumerics(TableCatalogEntry &table);
	bool IsCTEReference(const BaseTableRef &ref);
	//! Whether one of the first WITH clauses at the current position has a visible CTE with the name
	bool HasCTE(const Identifier &name, idx_t cte_count);
	//! The number of the first CTEs of a WITH clause that the current position can use
	idx_t VisibleCTECount(const CommonTableExpressionMap &ctes);

	//! The FROM clause of a query in Postgres, or the tables of an UPDATE, DELETE or MERGE
	struct FromClause {
		FromClause() : scope_count(0) {
		}
		FromClause(vector<reference<TableRef>> tables, idx_t scope_count)
		    : tables(std::move(tables)), scope_count(scope_count) {
		}

		vector<reference<TableRef>> tables;
		//! The number of scopes around the query
		idx_t scope_count;
	};

	//! What an expression can use of a SELECT, a join or an UPDATE, DELETE or MERGE around it
	struct NameScope {
		NameScope(FromClause from_clause, idx_t cte_count, bool has_system_columns)
		    : tables(from_clause.tables), from_clause(std::move(from_clause)), cte_count(cte_count),
		      has_system_columns(has_system_columns) {
		}

		//! The FROM clause, the sides of a join or the tables of the statement, which DuckDB looks into together
		vector<reference<TableRef>> tables;
		//! The FROM clause that the tables are part of
		FromClause from_clause;
		//! The number of CTE maps that the tables can use
		idx_t cte_count;
		//! Whether Postgres finds its system columns there
		bool has_system_columns;
		//! Whether only DuckDB finds the tables at the current position, e.g. in the condition of a nested join
		bool is_hidden = false;
		//! Whether DuckDB only finds the groups of the tables, as in a HAVING clause outside of its aggregates
		bool only_groups = false;
		//! Whether a key of GROUPING SETS has a column of an outer query
		bool has_outer_key = false;
		//! The columns by the name of the table, empty for all tables
		identifier_map_t<identifier_map_t<LogicalType>> columns;
		//! The results that the current position can use by their alias
		identifier_map_t<optional_ptr<const ParsedExpression>> aliases;
		//! The keys of the GROUP BY that the current position can use
		vector<const_reference<ParsedExpression>> groups;
	};

	//! What a name is, the first ones by the number of names up to that of the column
	enum class NameKind : uint8_t { NONE, COLUMN, TABLE_COLUMN, SCHEMA_COLUMN, ROW, ALIAS };
	//! Where a name is found
	struct NameMatch {
		explicit NameMatch(idx_t scope_count = 0, NameKind kind = NameKind::NONE)
		    : scope_count(scope_count), kind(kind) {
		}

		//! The number of scopes up to the one with the name, zero if no scope has it
		idx_t scope_count;
		NameKind kind;
	};

	void PushScope(vector<reference<TableRef>> tables);
	//! Adds the tables of a writing statement to the scopes, for an expression outside of all queries
	void PushStatementScopes();
	//! Calls a function with the scopes of a writing statement when an expression is outside of all queries
	void UseStatementScopes(const std::function<void()> &callback);
	//! Sets whether Postgres finds the sides of the joins around the current position of a FROM clause
	void HideScopes(bool is_hidden);
	//! Refuses a query in which DuckDB and Postgres find a name, an aggregate or GROUPING in different queries
	void VerifyNames(const SelectNode &node);
	void VerifyNames(const ParsedExpression &expr);
	void VerifyColumn(const ColumnRefExpression &column);
	void VerifyStar(const StarExpression &star);
	void VerifyAlias(const ColumnRefExpression &column, idx_t alias_scope, idx_t column_scope);
	void VerifyGrouping(const OperatorExpression &grouping);
	string WriteVerifiedAggregate(const FunctionExpression &func);
	string WriteFunctionInternal(const FunctionExpression &func);
	//! Adds a column of the first scopes to the aggregates that are being written
	void AddAggregateColumn(idx_t scope_count);
	//! The type of an expression that is known without a bind, if any
	optional_ptr<const LogicalType> FindType(const ParsedExpression &expr) const;
	//! Whether a call returns a DOUBLE in DuckDB and a NUMERIC in Postgres
	bool ReturnsNumeric(const ParsedExpression &expr) const;
	//! The type of an expression, INVALID in a statement in which no FLOAT is a DOUBLE PRECISION in Postgres
	LogicalType InferFloatType(const ParsedExpression &expr);
	//! The type of values that DuckDB converts to a common one after another value, e.g. in a column of VALUES
	LogicalType InferCommonType(const LogicalType &type, const ParsedExpression &value);
	//! Write an operand of an arithmetic operator, which is a REAL when DuckDB computes a FLOAT
	string WriteOperand(const ParsedExpression &operand, bool is_float);
	//! Write a value that DuckDB converts to a common type, e.g. a result of a CASE
	string WriteCommonValue(const ParsedExpression &value, const LogicalType &type);
	//! Write a constant of another type with the cast of DuckDB
	string WriteConstantAs(const Value &value, const LogicalType &type);
	//! The number of scopes up to that of the query in which DuckDB computes an aggregate
	idx_t FindAggregateScope(const ParsedExpression &aggregate);
	//! Calls a function for an expression that can use all columns of the tables of a scope
	void UseColumns(idx_t scope_count, const std::function<void()> &callback);
	//! Whether DuckDB and Postgres can find a column in different scopes, without a look at the columns of the tables
	bool IsAmbiguous(const ColumnRefExpression &column);
	//! Finds a column as DuckDB does, in one query after the other
	NameMatch FindName(const ColumnRefExpression &column);
	//! Finds a column as Postgres does, which looks for columns in all queries before it looks for a row
	NameMatch FindPostgresName(const ColumnRefExpression &column);
	//! What a column is in the tables of a scope, a field can be one of a column without fields if any type counts
	NameKind MatchName(idx_t scope_index, const ColumnRefExpression &column, bool any_type = false);
	//! Whether an expression only uses columns and rows of the tables of a scope
	bool DefinesColumns(idx_t scope_index, const ParsedExpression &expr);
	//! The type of the column at a position of a name in the tables of a scope, if there is one
	optional_ptr<const LogicalType> FindColumn(idx_t scope_index, const vector<Identifier> &names, idx_t column_index);
	//! The number of scopes up to the innermost one with an expression in its groups, or zero
	idx_t FindGroup(const ParsedExpression &expr);
	bool IsGroup(const NameScope &scope, const ColumnRefExpression &column);
	bool HasAlias(const NameScope &scope, const ColumnRefExpression &column);
	bool LosesSchema(const NameScope &scope, idx_t column_index);
	//! The Postgres spelling of an identifier
	const string &GetSpelling(const string &identifier);
	//! Whether Postgres can take a column for one that it adds to its tables
	bool IsSystemColumn(const Identifier &name);
	//! Whether a scope has the table that the first names tell
	bool HasTable(const NameScope &scope, const vector<Identifier> &names, idx_t count);
	//! The number of names that tell the table of a column
	idx_t TableNameCount(const NameScope &scope, const vector<Identifier> &names);
	//! The position of the column in a name as it is written
	idx_t WrittenColumnIndex(const vector<Identifier> &names);
	//! The columns of a scope, or of its table with a name
	const identifier_map_t<LogicalType> &GetColumns(idx_t scope_index, const Identifier &name);
	//! Whether the columns of a table are known without a bind
	bool HasColumns(TableRef &table);
	//! Determines the columns of a table that uses nothing around it, returns false if it cannot be bound
	bool InferColumns(TableRef &table);
	//! Determines the columns of all tables of a FROM clause, returns false if it cannot be bound
	bool InferColumns(const FromClause &from_clause);
	//! Sets the columns of a table from the type of its rows
	void AddColumns(TableRef &table, const LogicalType &row_type);
	//! The type of the only result of a query inside of the first scopes, INVALID if it cannot be determined
	LogicalType InferNestedType(unique_ptr<SelectStatement> query, idx_t scope_count);
	//! A name that the statement does not use, for a query that only determines types
	Identifier GetUnusedName();
	//! The types of the results of a query, empty in a statement in which no FLOAT is a DOUBLE PRECISION in Postgres
	vector<LogicalType> InferResultTypes(const QueryNode &node);
	//! The types of the results of a set operation whose CTEs are in scope
	vector<LogicalType> InferBranchTypes(const SetOperationNode &node);

	void CollectResultNodes(const QueryNode &node);
	string WriteResultCast(const string &expr, idx_t column_index);
	string WriteResultCast(const string &expr, const LogicalType &type);
	//! The type DuckDB binds an expression at the current position in the query to - INVALID if unknown
	LogicalType InferType(const ParsedExpression &expr);
	LogicalType InferTypeInternal(const ParsedExpression &expr);
	//! The type of an expression, only with the tables and CTEs that DuckDB finds at its position, INVALID if unknown
	LogicalType InferValueType(const ParsedExpression &expr);
	//! The type of a value that can be a negative zero, INVALID if the signs of zeros are not written.
	//! When it is unknown the statement is written again without them.
	LogicalType InferZeroType(const ParsedExpression &expr);
	//! Whether a value is a FLOAT or DOUBLE that DuckDB can compute as a negative zero
	bool CanBeNegativeZero(const ParsedExpression &expr);
	//! Replaces the columns and subqueries of an expression by columns of a table that has one of each type
	void ReplaceSources(unique_ptr<ParsedExpression> &expr, vector<LogicalType> &source_types);
	//! The type of a column of the current query or of one around it, INVALID if unknown
	LogicalType InferOuterColumnType(const ColumnRefExpression &column_ref);
	//! The result types of a query (empty if they cannot be determined)
	vector<LogicalType> InferQueryTypes(const QueryNode &node);
	void CollectScopeTables(const TableRef &ref, vector<reference<const BaseTableRef>> &tables, bool &only_base_tables);
	//! The result types of a query that has all of its CTEs (empty if they cannot be determined)
	vector<LogicalType> BindTypes(QueryNode &probe, const vector<const_reference<ParsedExpression>> &parts = {});
	//! The table a (base table) binding refers to at the current position in the query
	optional_ptr<TableCatalogEntry> FindBindingTable(const Identifier &binding);
	string WriteOrderingKey(const ParsedExpression &expr);
	//! "ordering" - whether the operands are ordered (e.g. <, BETWEEN), as opposed to compared for equality
	vector<string> WriteComparisonOperands(const vector<reference<const ParsedExpression>> &operands,
	                                       bool ordering = false);
	string WriteFirstOperand(const vector<reference<const ParsedExpression>> &operands, bool ordering);
	//! Write an expression that is written "copies" times or that Postgres copies, the copies multiply with each level
	string WriteRepeated(const ParsedExpression &expr, idx_t copies, bool is_float = false);
	//! Whether a function is a sum of FLOAT or DOUBLE values
	bool IsDoubleSum(const string &name, const vector<FunctionArgument> &arguments);
	//! Write an expression that is ordered (ORDER BY key, operand of <, min, ...) - DuckDB orders strings
	//! byte-wise, so the C collation is pinned when the database collation orders them differently
	string WriteOrderedOperand(const string &expr_str, const LogicalType &type);
	string WriteOrderedExpression(const ParsedExpression &expr);
	string WriteStringOperand(const ParsedExpression &expr);
	string WriteCast(const ParsedExpression &child, const LogicalType &target_type);
	string WriteCast(const string &child_str, const LogicalType &source_type, const LogicalType &target_type);
	string WriteLength(const string &name, const ParsedExpression &child);

	string WriteQueryNode(const QueryNode &node);
	void WriteCreateTable(CreateStatement &statement, PostgresWriterResult &result);
	void WriteCreateView(CreateViewInfo &info, PostgresWriterResult &result);
	string WriteDrop(const DropInfo &info, PostgresWriterResult &result);
	void VerifyEntryExists(CatalogType type, const QualifiedName &name);
	string WriteAlter(const AlterInfo &info, PostgresWriterResult &result);
	string WriteQualifiedTableName(const QualifiedName &name);
	//! The Postgres schema and name of an entry
	pair<string, string> ResolveEntryName(const QualifiedName &name);
	string WriteSelectNode(const SelectNode &node);
	string WriteSetOperationNode(const SetOperationNode &node);
	string WriteRecursiveCTENode(const RecursiveCTENode &node);
	//! Convert a value or an array from or to a type with a FLOAT, empty if there is none
	string ConvertFloat(const string &expr, const LogicalType &type, const LogicalType &target_type);
	//! Refuse a join that merges a FLOAT with a column of another type
	void VerifyMergedColumns(TableRef &left, TableRef &right, const vector<Identifier> &names);
	//! Convert a result of a query to the type that it needs, empty if it stays
	string ConvertResult(const string &expr, const LogicalType &type, const LogicalType &target_type);
	//! The types of the results of a query in Postgres
	vector<LogicalType> GetPostgresTypes(vector<LogicalType> types);
	//! Refuse to combine queries whose results Postgres converts in another way than DuckDB
	void VerifyResults(const vector<const_reference<QueryNode>> &queries, const vector<LogicalType> &needed);
	string WriteUpdateNode(const UpdateQueryNode &node);
	string WriteDeleteNode(const DeleteQueryNode &node);
	string WriteInsertNode(const InsertQueryNode &node);
	string WriteMergeNode(const MergeQueryNode &node);
	string WriteOnConflict(const OnConflictInfo &info, TableCatalogEntry &table, const Identifier &target_binding,
	                       const vector<reference<const ColumnDefinition>> &columns,
	                       optional_ptr<const ExpressionListRef> values_list,
	                       const vector<reference<const ColumnDefinition>> &value_columns);
	string WriteSetClause(const UpdateSetInfo &set_info, TableCatalogEntry &table, bool on_conflict);
	string WriteAssignment(const ParsedExpression &expr, TableCatalogEntry &table, const ColumnDefinition &column,
	                       optional_ptr<const LogicalType> source_type_override = nullptr);
	string WriteAssignmentCast(const string &expr_str, const LogicalType &source_type, TableCatalogEntry &table,
	                           const ColumnDefinition &column);
	string WriteColumnName(TableCatalogEntry &table, const ColumnDefinition &column);
	string WriteReturningList(const vector<unique_ptr<ParsedExpression>> &returning_list);
	TableCatalogEntry &GetTargetTable(const TableRef &ref);
	string WriteCTEMap(const CommonTableExpressionMap &cte_map);
	string WriteResultModifiers(const QueryNode &node,
	                            optional_ptr<const vector<unique_ptr<ParsedExpression>>> select_list = nullptr);
	//! Write an average or a variance of integers or decimals, Postgres computes a NUMERIC and DuckDB a DOUBLE
	bool TryWriteDoubleAggregate(const ParsedExpression &expr, string &result);
	//! Whether DuckDB rewrites the averages in the plan of the statement to sum(x) / count(x) in DOUBLE, by their
	//! numbers. It divides the exact sum of the others
	const unordered_map<idx_t, bool> &GetPlannedAverages();
	//! DuckDB plans neither what repeats a group nor an ORDER BY key that repeats a result. Their averages are
	//! computed as those of the group or of the result
	void PlanRepeatedAverages(const SelectNode &node);
	//! "node" - the query whose result is ordered, nullptr for the ORDER BY of a window / aggregate
	string WriteOrderList(const vector<OrderByNode> &orders, optional_ptr<const QueryNode> node = nullptr);

	//! Writes a FROM clause, an entry of a USING clause or the source of a MERGE
	string WriteFromClause(TableRef &ref, bool lateral = false);
	string WriteTableRef(const TableRef &ref, bool lateral = false);
	string WriteTableAlias(const TableRef &ref);

	string WriteExpression(const ParsedExpression &expr);
	string WriteExpressionList(const vector<unique_ptr<ParsedExpression>> &expressions, const string &separator = ", ");
	string WriteArgumentList(const vector<FunctionArgument> &arguments);
	string WriteFunction(const FunctionExpression &func);
	string WriteFunctionCall(const string &function_name, const vector<FunctionArgument> &children, bool distinct,
	                         const string &order_by);
	string WriteAggregate(const FunctionExpression &func, const string &name);
	//! Whether an aggregate is a sum over REAL values, which is written over a cast to DOUBLE PRECISION
	bool IsFloatSum(const string &name, const vector<FunctionArgument> &children);
	bool TryWriteSpecialFunction(const string &name, const vector<FunctionArgument> &children, string &result);
	string WriteDatePart(const string &part, const ParsedExpression &arg);
	string WriteDateDiff(const string &part, const ParsedExpression &start, const ParsedExpression &end);
	string WriteRound(const vector<FunctionArgument> &children, bool half_even);
	string WriteDivision(const ParsedExpression &left, const ParsedExpression &right, bool is_float);
	bool HasDefaultDivisionSemantics();
	string WriteFrameOffset(const WindowExpression &window, const ParsedExpression &offset, const string &mode);
	string WriteWindow(const WindowExpression &window);
	string WriteOperator(const OperatorExpression &op);
	string WriteCase(const CaseExpression &case_expr);
	string WriteSubquery(const SubqueryExpression &subquery);
	//! A value function without parentheses, empty for a column
	string WriteValueFunction(const ColumnRefExpression &column_ref);
	string WriteColumnRef(const ColumnRefExpression &column_ref);
	string WriteConstant(const Value &value);
	string WriteType(const LogicalType &type);
	string WriteIdentifier(const Identifier &identifier);
	string WriteIdentifier(const string &identifier);

private:
	ClientContext &context;
	PostgresCatalog &catalog;
	//! The Postgres spelling of identifiers, keyed case-insensitively
	case_insensitive_map_t<string> identifier_spelling;
	//! The names of the columns of the tables referenced by the query
	case_insensitive_set_t catalog_columns;
	//! The names that the results of the queries can have
	identifier_set_t result_names;
	//! The types columns are read as by DuckDB, if they differ from their Postgres type ("?" if ambiguous)
	case_insensitive_map_t<string> column_read_types;
	//! The aliases of single-column table functions (without column aliases), and the names of the functions
	case_insensitive_map_t<string> table_function_aliases;
	//! The tables base table references are bound to
	case_insensitive_map_t<reference<TableCatalogEntry>> binding_tables;
	//! The names tables are bound to in the query (table names, aliases, CTE names)
	case_insensitive_set_t table_bindings;
	//! Identifiers which have multiple spellings in the Postgres catalog - written as specified in the query
	case_insensitive_set_t ambiguous_identifiers;
	//! The scopes around the current position that DuckDB looks for names in, the innermost one at the end
	vector<NameScope> name_scopes;
	//! The FROM clause that is being written
	FromClause current_from_clause;
	//! The number of scopes around each aggregate that is being written, and the number up to its innermost column
	vector<pair<idx_t, idx_t>> aggregate_scopes;
	//! The CTE names visible at the current position in the query
	vector<reference<const CommonTableExpressionMap>> cte_scopes;
	//! The columns of the tables, subqueries and functions of the FROM clauses
	unordered_map<const TableRef *, identifier_map_t<LogicalType>> table_columns;
	//! The number of CTEs that the CTE being written can use of its WITH clause
	unordered_map<const CommonTableExpressionMap *, idx_t> visible_ctes;
	//! The tables in scope at the current position in the query (e.g. the FROM clause of the enclosing SELECT,
	//! or the target and FROM clause of an UPDATE)
	vector<vector<reference<const unique_ptr<TableRef>>>> table_scopes;
	//! Whether the query formats dates / times as text, which requires the ISO DateStyle
	bool requires_iso_date_style = false;
	//! Whether the result of the query depends on the session time zone
	bool requires_time_zone = false;
	//! Whether the signs of zeros are written as in DuckDB, which needs the types of their values
	bool has_signed_zeros = true;
	//! The target tables of the clauses of an INSERT, table_columns refers to them
	vector<unique_ptr<TableRef>> target_tables;
	//! The aggregates that are written in place of others, type_cache and bound_types refer to them
	vector<unique_ptr<ParsedExpression>> replaced_aggregates;
	//! Expressions that the writer built, the type cache holds their addresses
	vector<unique_ptr<ParsedExpression>> built_expressions;
	//! The statement that is being written
	optional_ptr<const QueryNode> written_statement;
	//! The number of averages in the statement and the result of GetPlannedAverages
	idx_t average_count = 0;
	unique_ptr<unordered_map<idx_t, bool>> planned_averages;
	//! Cache of inferred expression types
	unordered_map<const ParsedExpression *, LogicalType> type_cache;
	//! The types of expressions in a statement that calls floor, ceil or trunc
	unordered_map<const ParsedExpression *, LogicalType> bound_types;
	//! The types that the results of a query need, INVALID where no FLOAT takes part
	unordered_map<const QueryNode *, vector<LogicalType>> needed_types;
	//! The types of the results of queries that are combined, known behind their texts
	unordered_map<const QueryNode *, vector<LogicalType>> written_types;
	//! The queries with several grouping sets and a key that Postgres can replace by a constant, also in a set
	//! operation
	unordered_set<const QueryNode *> constant_keys;
	//! Cache of the types of the results of queries
	unordered_map<const QueryNode *, vector<LogicalType>> result_cache;
	//! Whether the statement calls floor, ceil or trunc with a FLOAT or an unknown type (DOUBLE PRECISION in Postgres)
	bool widens_floats = false;
	//! Whether a DOUBLE in the statement can be a NUMERIC in Postgres
	bool has_numerics = false;
	//! The SELECT nodes producing the query result (e.g. the children of a top-level UNION), and the
	//! types DuckDB binds the result to
	unordered_set<const QueryNode *> result_nodes;
	optional_ptr<const vector<LogicalType>> result_types;
	//! The nesting depth of the query node that is being written
	idx_t query_depth = 0;
	//! How often the expression that is being written is repeated in the statement
	idx_t copy_count = 1;
	//! The target table of the ON CONFLICT DO UPDATE clause that is being written (if any)
	optional_ptr<TableCatalogEntry> on_conflict_target;
	idx_t on_conflict_depth = 0;
	string on_conflict_binding;
	//! Counter for generating aliases for unnamed subqueries
	idx_t unnamed_subquery_index = 0;
};

} // namespace duckdb
