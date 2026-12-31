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
class JoinRef;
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
class SubqueryExpression;
class TableCatalogEntry;
class WindowExpression;
struct PostgresOrderedColumn;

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

//! A branch of a set operation or a recursive CTE, DuckDB casts its results to the types of the whole query
struct PostgresBranch {
	vector<LogicalType> types;
	vector<Identifier> names;
	vector<LogicalType> common_types;
};

//! A column of a FROM clause
struct PostgresStarColumn {
	PostgresStarColumn(const ParsedExpression &expr_p, optional_ptr<const TableRef> table_p)
	    : expr(expr_p), table(table_p) {
	}

	//! What DuckDB reads for the column
	reference<const ParsedExpression> expr;
	//! Its table, nullptr for a merged column that is not the one of a single table in both systems
	optional_ptr<const TableRef> table;
	//! Whether it is a column in Postgres, not a COALESCE or a cast
	bool is_column = true;
	//! The columns that joins with a USING clause and NATURAL joins merge in it
	vector<reference<const ParsedExpression>> merged_columns;
};

//! The number of table scopes around the CTEs of a query, and the number of its CTEs that are visible
struct PostgresCTEPosition {
	idx_t table_scope_count;
	idx_t visible_ctes;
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

	//! Serialize the query of a view of the schema
	static PostgresWriterResult WriteViewQuery(ClientContext &context, PostgresCatalog &catalog,
	                                           const Identifier &schema, const CreateViewInfo &info);

	//! Call the callback for all base table references of the query that are not references to a CTE that is
	//! visible at their position
	static void EnumerateTables(QueryNode &node, const std::function<void(BaseTableRef &ref)> &callback);
	//! Call the callback for the expressions of a query, of its CTEs, of the queries in its FROM clause and of the
	//! branches of its set operations, a table function has only its arguments
	static void EnumerateExpressions(QueryNode &node, const std::function<void(ParsedExpression &expr)> &callback);
	//! Qualify all base table references with the catalog name again (the optimizer strips it before
	//! pushdown), so that the query can be bound by DuckDB itself
	static void QualifyTables(QueryNode &node, const Identifier &catalog_name);

private:
	//! Collect the Postgres spelling of all identifiers referenced by the query
	void CollectNames(QueryNode &node);
	void CollectNames(TableRef &ref);
	void CollectNames(ParsedExpression &expr);
	void AddCatalogName(const string &name);
	void AddCatalogColumnName(const string &name);
	void AddQueryName(const Identifier &name);
	optional_ptr<TableCatalogEntry> LookupTable(const BaseTableRef &ref);
	optional_ptr<TableCatalogEntry> LookupTable(const QualifiedName &qualified_name);
	void AddTableNames(TableCatalogEntry &table);
	bool IsCTEReference(const BaseTableRef &ref);

	void CollectResultNodes(const QueryNode &node);
	string WriteResultCast(const string &expr, idx_t column_index);
	string WriteResultCast(const string &expr, const LogicalType &type);
	//! The type DuckDB binds an expression at the current position in the query to - INVALID if unknown
	LogicalType InferType(const ParsedExpression &expr);
	LogicalType InferTypeInternal(const ParsedExpression &expr);
	//! The type of a column of a base table of an enclosing query (e.g. a correlated or a LATERAL reference)
	LogicalType InferOuterColumnType(const ColumnRefExpression &column_ref);
	//! The result types of a query (empty if they cannot be determined)
	vector<LogicalType> InferQueryTypes(const QueryNode &node);
	void CollectScopeTables(const TableRef &ref, vector<reference<const BaseTableRef>> &tables, bool &only_base_tables);
	//! The result types and names of a query (empty if they cannot be determined)
	vector<LogicalType> InferQueryTypes(const QueryNode &node, vector<Identifier> &names);
	//! The table a (base table) binding refers to at the current position in the query
	optional_ptr<TableCatalogEntry> FindBindingTable(const Identifier &binding);
	//! The table of the current scope that a column reference reads, if the reference names one
	optional_ptr<TableCatalogEntry> FindColumnTable(const ColumnRefExpression &colref);
	string WriteOrderingKey(const ParsedExpression &expr);
	//! "as_expression" writes a key that is a result as the expression of the result
	string WriteGroupingKey(const ParsedExpression &expr, const SelectNode &node, bool as_expression);
	//! Refuse a view that uses an alias in an expression, where Postgres finds only columns of the FROM clause
	void VerifySelectAliases(const SelectNode &node);
	//! Refuse a view that reads a row of a table, or a column by a name that Postgres does not find or finds elsewhere
	void VerifyViewColumn(const ColumnRefExpression &column_ref);
	//! Refuse a field of a composite column when Postgres takes the names for a column of an outer table
	void VerifyField(const vector<Identifier> &names);
	//! Refuse a view with a table that Postgres does not find by its name, or with a name that is another CTE there
	void VerifyViewTable(const TableRef &ref);
	//! Refuse a column that several of the tables on the left of a part of a FROM clause have
	void VerifyLeftColumn(const Identifier &name);
	//! Refuse the row of a table when an outer query or a table on the left has a column of its name
	void VerifyRow(const Identifier &name);
	//! Refuse a join whose condition reads a table on the left of the join, where Postgres does not find it
	void VerifyJoinCondition(const JoinRef &join);
	//! Refuse a part of a FROM clause with a column of an outer query that Postgres looks for in a table on the left
	void VerifyLateralColumns(TableRef &ref, bool lateral);
	//! Whether tables have the column that a reference names
	bool HasReferencedColumn(const vector<reference<const unique_ptr<TableRef>>> &tables,
	                         const vector<Identifier> &names, idx_t table_scope_count);
	//! The position of the name of a column in a reference with the names of its table and fields, invalid if the
	//! tables do not have it
	optional_idx FindColumnName(const vector<reference<const unique_ptr<TableRef>>> &tables,
	                            const vector<Identifier> &names, idx_t table_scope_count);
	//! Whether a name in the HAVING clause is a grouping column, which comes before an alias, "columns" has the names
	//! of the columns of the FROM clause
	bool IsGroupingColumn(const SelectNode &node, const ColumnRefExpression &name, const vector<Identifier> &columns);
	//! Replaces the aliases in a HAVING clause with their expressions, returns whether there are any
	bool ReplaceHavingAliases(const SelectNode &node, unique_ptr<ParsedExpression> &expr, vector<Identifier> &columns);
	//! Refuse a column in the HAVING clause of a subquery that DuckDB takes from an outer query
	void VerifyHavingColumns(const SelectNode &node, const ParsedExpression &having);
	//! The HAVING clause, "has_alias" gets whether it has aliases
	string WriteHaving(const SelectNode &node, bool &has_alias);
	//! Give the result of a function the collation of the database when its arguments are written as ordered operands
	string RestoreCollation(const string &call, const Identifier &function_name, const ParsedExpression &expr);
	//! The name of the entry of a DROP or ALTER, one without a schema can be in a schema that the session has set
	QualifiedName ResolveTarget(CatalogType type, const QualifiedName &name);
	//! The names of the results of a query and the position of the first result of each entry of its select list, no
	//! names and only the positions up to the first star when the columns of a star are not known
	vector<Identifier> GetResultNames(const QueryNode &node, vector<idx_t> &positions);
	//! Find the result that a key of an ORDER BY refers to or repeats
	bool TryFindResult(const QueryNode &node, const ParsedExpression &key, PostgresOrderedColumn &column);
	//! The keys of an ORDER BY or of a DISTINCT ON, ORDER BY ALL has several keys
	vector<vector<string>> WriteOrderKeys(const vector<reference<const ParsedExpression>> &exprs,
	                                      optional_ptr<const QueryNode> node);
	//! The names of the columns of a star over the FROM clause of a query, returns false if they are not known,
	//! "with_outer" - whether the tables of outer queries are read too
	bool GetStarNames(const SelectNode &select, const Identifier &relation, vector<Identifier> &names,
	                  bool with_outer = false);
	//! The columns in a select list with a name, "is_ambiguous" is set when the name alone is another one in Postgres
	vector<reference<const ParsedExpression>> FindResultColumns(const SelectNode &select,
	                                                            const ColumnRefExpression &name, bool &is_ambiguous);
	//! "ordering" - whether the operands are ordered (e.g. <, BETWEEN), as opposed to compared for equality
	vector<string> WriteComparisonOperands(const vector<reference<const ParsedExpression>> &operands,
	                                       bool ordering = false);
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
	//! Bind the query of a view, returns the plan and the types of its columns
	BoundStatement BindViewQuery(QueryNode &query);
	//! Give the results of the query of a view the names of DuckDB
	string WriteViewResults(const QueryNode &query, const string &query_str);
	//! The names of the results of a query in the spelling that the statement has for them
	vector<string> WriteResultNames(const vector<Identifier> &names);
	//! Determine the type of an expression of a view where the query has it
	void InferViewType(const ParsedExpression &expr);
	//! The result types and names of a query that is inside of the first table scopes, empty if they are not known
	vector<LogicalType> InferViewQueryTypes(const QueryNode &node, idx_t table_scope_count, vector<Identifier> &names);
	//! Bind a query with the CTEs of the enclosing queries, and as a lateral join with their tables
	vector<LogicalType> BindViewProbe(const QueryNode &node, idx_t table_scope_count, bool has_tables,
	                                  vector<Identifier> &names);
	//! Refuse the aggregates of a query that Postgres computes in an outer query
	void VerifyAggregates(const SelectNode &node);
	string WriteCTEQuery(const Identifier &name, const QueryNode &query);
	//! Determine the types of the branches of a set operation of a view, a recursive CTE has those of its first term
	void AddBranches(const QueryNode &node);
	//! Write a branch of a view with casts to the types of the whole query
	bool TryWriteBranch(const QueryNode &node, string &result);
	//! The types that DuckDB casts the values of a VALUES list of a view to
	vector<LogicalType> GetValuesTypes(const ExpressionListRef &ref);
	//! A row of a VALUES list, with casts to the types (if any)
	string WriteValuesRow(const vector<unique_ptr<ParsedExpression>> &values, const vector<LogicalType> &types);
	//! Write one of the values that an expression can return, with a cast to the type of the expression
	string WriteCommonValue(const ParsedExpression &value, const ParsedExpression &expr);
	string WriteCommonValue(const ParsedExpression &value, const LogicalType &target_type);
	//! Cast a value to the type that DuckDB gives it together with other values
	string WriteCommonCast(const string &child_str, const LogicalType &source_type, const LogicalType &target_type);
	//! Whether DuckDB casts the operands of an operation of a view to FLOAT, Postgres computes a REAL and another
	//! number as DOUBLE PRECISION
	bool IsFloatOperation(const vector<reference<const ParsedExpression>> &operands);
	void WriteCreateView(CreateViewInfo &info, PostgresWriterResult &result);
	string WriteDrop(const DropInfo &info, PostgresWriterResult &result);
	void VerifyEntryExists(CatalogType type, const QualifiedName &name);
	string WriteAlter(const AlterInfo &info, PostgresWriterResult &result);
	string WriteQualifiedTableName(const QualifiedName &name);
	//! Whether a * has to be written as its columns, for their order, their types, their keys or the collation of an
	//! ORDER BY
	bool MustExpandStars(const SelectNode &node);
	//! Whether a grouping key is a column that is written as an expression (e.g. with a cast)
	bool HasWrittenKey(const SelectNode &node);
	//! Replace each * of a SELECT with its columns, in the order of DuckDB
	const SelectNode &ExpandStars(const SelectNode &node);
	//! The columns of a table or a join in a *
	const vector<PostgresStarColumn> &GetStarColumns(TableRef &ref);
	//! The same for a FROM clause that is seen by the first "table_scope_count" table scopes
	const vector<PostgresStarColumn> &GetStarColumns(TableRef &ref, idx_t table_scope_count);
	//! The condition of a join with a USING clause or of a NATURAL join
	string WriteMergeCondition(const JoinRef &join);
	//! Whether one of the queries around the current position has such a join
	bool HasMergedColumns();
	//! What DuckDB reads for a name that such a join merges
	optional_ptr<const ParsedExpression> FindMergedColumn(const ColumnRefExpression &column_ref);
	//! The Postgres schema and name of an entry
	pair<string, string> ResolveEntryName(const QualifiedName &name);
	string WriteSelectNode(const SelectNode &node);
	string WriteSetOperationNode(const SetOperationNode &node);
	string WriteRecursiveCTENode(const RecursiveCTENode &node);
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
	//! "node" - the query whose result is ordered, nullptr for the ORDER BY of a window / aggregate
	string WriteOrderList(const vector<OrderByNode> &orders, optional_ptr<const QueryNode> node = nullptr);
	string WriteOrderDirection(const OrderByNode &order);
	//! Write a query of a view that orders its results in a query around it, if its own ORDER BY cannot pin the
	//! collation
	bool TryWriteOrderedResults(const QueryNode &node, string &result);

	string WriteTableRef(const TableRef &ref, bool lateral = false);
	string WriteTableAlias(const TableRef &ref);

	string WriteExpression(const ParsedExpression &expr);
	//! Writes an expression that is not a grouping key
	string WriteExpressionNode(const ParsedExpression &expr);
	//! Writes a column like the grouping key that it is
	string WriteKeyColumn(const ParsedExpression &key, const ParsedExpression &column);
	//! Removes the names of the tables in front of the columns of an expression
	void RemoveTableNames(unique_ptr<ParsedExpression> &expr);
	//! The select list entry at a position of the result or the column that a star has there
	optional_ptr<const ParsedExpression> FindPosition(const SelectNode &node, idx_t position);
	//! The select list entry that a GROUP BY expression names by its position or its alias
	optional_ptr<const ParsedExpression> FindGroupEntry(const SelectNode &node, const ParsedExpression &group);
	//! Whether an expression is a GROUP BY expression of a SELECT or a result that one of them names
	bool IsGroup(const SelectNode &node, const ParsedExpression &expr);
	//! A column of a query or of a query around it
	struct QueryColumn {
		//! The number of table scopes up to the one with its table, 0 if none has it
		idx_t table_scope_count;
		//! Its table, nullptr for a merged column that is not the one of a single table in both systems
		optional_ptr<const TableRef> table;
		//! Its name and the names of its fields, empty for the row of a table
		vector<Identifier> names;
		//! Whether it is a column in Postgres, not a COALESCE or a cast
		bool is_column;

		bool operator==(const QueryColumn &other) const;
		//! Whether another column is the same one or a field of it
		bool Contains(const QueryColumn &other) const;
	};
	//! A key of a SELECT with several grouping sets
	struct GroupingKey {
		//! The GROUP BY expression, or the result that it names
		reference<const ParsedExpression> expr;
		//! The same without the names of the tables
		unique_ptr<ParsedExpression> expression;
		vector<QueryColumn> columns;
		//! How many COALESCE are written around it, none around a key that is written as a column
		idx_t coalesce_count;
	};
	vector<GroupingKey> GetGroupingKeys(const SelectNode &node);
	//! A column that a star in a select list stands for
	struct StarEntry {
		unique_ptr<ParsedExpression> expr;
		QueryColumn column;
	};
	const vector<StarEntry> &GetStarEntries(const SelectNode &node, const ParsedExpression &star);
	//! A GROUP BY expression of a query
	struct GroupKey {
		//! The expression without the names of the tables
		unique_ptr<ParsedExpression> expression;
		//! The same as it is written
		string sql;
		vector<QueryColumn> columns;
		//! Whether it is a column in Postgres, not a cast of one or a COALESCE
		bool is_column;
		//! Whether a subquery in Postgres finds it where it is written as a column
		bool finds_column;
		//! Whether a subquery in Postgres can compute it from the other keys
		bool is_computed;

		//! Whether Postgres has one expression for it and another key
		bool IsSame(const GroupKey &other) const;
	};
	//! A query with a GROUP BY or HAVING clause
	struct GroupedQuery {
		explicit GroupedQuery(const SelectNode &node) : node(node) {
		}

		const SelectNode &node;
		//! The GROUP BY expressions and the results that they name
		vector<reference<const ParsedExpression>> groups;
		vector<GroupKey> keys;
		//! The number of table scopes around a subquery of the query
		idx_t table_scope_count = 0;
	};
	//! A grouped query around the subquery that is being written
	struct OuterQuery {
		reference<const GroupedQuery> query;
		//! Whether the subquery is in the HAVING clause of a query inside of another one
		bool is_having;
	};
	const GroupedQuery &GetGroupedQuery(const SelectNode &node);
	//! Finds the column of a name in the innermost of the first "table_scope_count" table scopes that has it
	QueryColumn FindQueryColumn(const vector<Identifier> &names, idx_t table_scope_count);
	void CollectQueryColumns(const ParsedExpression &expr, vector<QueryColumn> &columns);
	//! The number of table scopes up to the innermost query that an expression reads a column of
	idx_t GetTableScopeCount(const ParsedExpression &expr);
	//! The key that an expression is, "expression" is a copy without the names of the tables
	optional_ptr<const GroupKey> FindKey(const GroupedQuery &query, const ParsedExpression &expr,
	                                     const ParsedExpression &expression);
	//! Whether a column is a key, a field of a key or a column of another query, "is_written" only finds the keys that
	//! are written as columns
	bool IsGroupedColumn(const GroupedQuery &query, const QueryColumn &column, bool is_written);
	//! Whether the primary key of a table is grouped, the rows of a group have the same columns of the table then
	bool HasGroupedPrimaryKey(const GroupedQuery &query, const TableRef &ref);
	//! Whether a subquery in Postgres can read a column of a grouped query
	bool IsReadable(const GroupedQuery &query, const QueryColumn &column);
	void VerifyHavingColumn(const GroupedQuery &query, const QueryColumn &column);
	string WriteExpressionList(const vector<unique_ptr<ParsedExpression>> &expressions, const string &separator = ", ");
	string WriteArgumentList(const vector<FunctionArgument> &arguments);
	string WriteFunction(const FunctionExpression &func);
	string WriteFunctionCall(const string &function_name, const vector<FunctionArgument> &children, bool distinct,
	                         const string &order_by);
	string WriteAggregate(const FunctionExpression &func, const string &name);
	bool TryWriteSpecialFunction(const string &name, const vector<FunctionArgument> &children, string &result);
	string WriteDatePart(const string &part, const ParsedExpression &arg);
	string WriteDateDiff(const string &part, const ParsedExpression &start, const ParsedExpression &end);
	string WriteRound(const vector<FunctionArgument> &children, bool half_even);
	string WriteDivision(const ParsedExpression &left, const ParsedExpression &right);
	bool HasDefaultDivisionSemantics();
	string WriteFrameOffset(const WindowExpression &window, const ParsedExpression &offset, const string &mode);
	string WriteWindow(const WindowExpression &window);
	string WriteOperator(const OperatorExpression &op);
	string WriteCase(const CaseExpression &case_expr);
	string WriteSubquery(const SubqueryExpression &subquery);
	string WriteColumnRef(const ColumnRefExpression &column_ref);
	//! Writes the fields of a composite value that are named from an index on
	string WriteFields(string result, const ParsedExpression &expr, const vector<Identifier> &names, idx_t index);
	string WriteConstant(const Value &value);
	string WriteType(const LogicalType &type);
	string WriteIdentifier(const Identifier &identifier);
	string WriteIdentifier(const string &identifier);
	//! The table, subquery or function with a name in a FROM clause, the name of the schema can be empty. The first
	//! "table_scope_count" table scopes decide whether it is a CTE
	optional_ptr<const TableRef> FindSchemaTable(const vector<reference<const unique_ptr<TableRef>>> &tables,
	                                             const Identifier &schema, const Identifier &name,
	                                             idx_t table_scope_count);
	optional_ptr<TableCatalogEntry> FindBindingTable(const Identifier &schema, const Identifier &binding);
	//! Writes the name of a table with the letters that it has in the innermost query with such a table, the name of
	//! its schema can be empty
	string WriteTableName(const Identifier &name, const Identifier &schema = Identifier());
	//! Whether a table is one of the CTEs that the first "table_scope_count" table scopes see
	bool IsCTEReference(const BaseTableRef &ref, idx_t table_scope_count);
	//! Writes the name of a CTE with the letters of its definition
	string WriteCTEName(const Identifier &name);
	//! Writes the USING clause of a join, refused if a column that it merges has other letters in one of the tables
	string WriteUsingClause(const JoinRef &join);
	//! The columns of a FROM clause or of one of its tables, empty if they cannot be determined
	const child_list_t<LogicalType> &GetColumns(const vector<reference<const unique_ptr<TableRef>>> &tables,
	                                            const Identifier &table, idx_t table_scope_count);
	//! The spelling of a column in the innermost query that has it, the name of the table can be empty
	Identifier FindColumnSpelling(const Identifier &table, const Identifier &name);

private:
	ClientContext &context;
	PostgresCatalog &catalog;
	//! The Postgres spelling of identifiers, keyed case-insensitively
	case_insensitive_map_t<string> identifier_spelling;
	//! The names of the columns of the tables referenced by the query
	case_insensitive_set_t catalog_columns;
	//! The types columns are read as by DuckDB, if they differ from their Postgres type ("?" if ambiguous)
	case_insensitive_map_t<string> column_read_types;
	//! The aliases of single-column table functions (without column aliases), and the names of the functions
	case_insensitive_map_t<string> table_function_aliases;
	//! The tables base table references are bound to
	case_insensitive_map_t<reference<TableCatalogEntry>> binding_tables;
	//! Whether the query of a view is written
	//! Its computed numbers are cast to the types DuckDB binds them to, nothing converts the columns of a view
	bool writes_view = false;
	//! The identifiers with a spelling of the query, the spelling of a catalog name replaces it
	case_insensitive_set_t query_names;
	//! The names of the table functions of a view without column aliases, and the names of the functions
	vector<pair<Identifier, Identifier>> view_table_functions;
	//! The SELECT nodes whose * was replaced with columns
	vector<unique_ptr<QueryNode>> expanded_nodes;
	//! The columns of FROM clauses, by their tables and by the name of the table with the columns
	map<vector<const TableRef *>, identifier_map_t<child_list_t<LogicalType>>> star_columns;
	//! The columns of the tables and joins in a query that merges columns
	unordered_map<const TableRef *, vector<PostgresStarColumn>> table_columns;
	//! Where the CTEs of the queries of a view are
	unordered_map<const CommonTableExpressionMap *, PostgresCTEPosition> cte_positions;
	//! The branches of set operations and recursive CTEs that are not written yet
	unordered_map<const QueryNode *, PostgresBranch> branches;
	//! The expressions that are written in place of others, e.g. the columns of a star
	vector<unique_ptr<ParsedExpression>> written_expressions;
	//! Whether a table referenced by the query has a column with fields
	bool has_composites = false;
	//! Whether a table has a list of column aliases, which can give a column the name of another one
	bool has_column_aliases = false;
	//! Whether a table of the statement has a FLOAT column or a cast of a view gives a FLOAT
	bool may_have_float = false;
	//! The SELECT node that is being written
	optional_ptr<const SelectNode> select_node;
	//! The keys of the SELECT that is being written if it has several grouping sets
	vector<GroupingKey> grouping_keys;
	//! The SELECT with a GROUP BY or HAVING clause of which an expression over its groups is being written
	optional_ptr<const SelectNode> grouped_node;
	//! Whether its HAVING clause is being written and it is inside of another query
	bool is_having = false;
	//! The grouped queries around the subquery that is being written
	vector<OuterQuery> outer_queries;
	//! The keys of the grouped queries that are being written
	unordered_map<const SelectNode *, GroupedQuery> grouped_queries;
	//! The columns of the stars in the select lists
	unordered_map<const ParsedExpression *, vector<StarEntry>> star_entries;
	struct LeftTables {
		vector<reference<const unique_ptr<TableRef>>> tables;
		//! The number of table scopes around the first table, each table has a scope for the right side of its join
		idx_t table_scope_count = 0;
	};
	//! The tables on the left of the joins that are being written, for each of their FROM clauses
	vector<LeftTables> left_tables;
	//! The names tables are bound to in the query (table names, aliases, CTE names)
	case_insensitive_set_t table_bindings;
	//! Identifiers which have multiple spellings in the Postgres catalog - written as specified in the query
	case_insensitive_set_t ambiguous_identifiers;
	//! The CTE names visible at the current position in the query
	vector<reference<const CommonTableExpressionMap>> cte_scopes;
	//! The tables in scope at the current position in the query (e.g. the FROM clause of the enclosing SELECT,
	//! or the target and FROM clause of an UPDATE)
	vector<vector<reference<const unique_ptr<TableRef>>>> table_scopes;
	//! Whether the query formats dates / times as text, which requires the ISO DateStyle
	bool requires_iso_date_style = false;
	//! Whether the result of the query depends on the session time zone
	bool requires_time_zone = false;
	//! Cache of inferred expression types
	unordered_map<const ParsedExpression *, LogicalType> type_cache;
	//! The SELECT nodes producing the query result (e.g. the children of a top-level UNION), and the
	//! types DuckDB binds the result to
	unordered_set<const QueryNode *> result_nodes;
	optional_ptr<const vector<LogicalType>> result_types;
	//! The nesting depth of the query node that is being written
	idx_t query_depth = 0;
	//! The target table of the ON CONFLICT DO UPDATE clause that is being written (if any)
	optional_ptr<TableCatalogEntry> on_conflict_target;
	idx_t on_conflict_depth = 0;
	string on_conflict_binding;
	//! Counter for generating aliases for unnamed subqueries
	idx_t unnamed_subquery_index = 0;
};

} // namespace duckdb
