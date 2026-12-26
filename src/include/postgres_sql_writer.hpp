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
struct BoundStatement;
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
class GroupByNode;
class OperatorExpression;
class PostgresCatalog;
class RecursiveCTENode;
class SelectNode;
class SetOperationNode;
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

//! The types that a term of a recursive CTE is cast from and to
struct PostgresTermTypes {
	vector<LogicalType> source_types;
	vector<LogicalType> target_types;
	//! Whether a select around the term casts its results
	bool wrapped;
};

//! An entry of a sum or a product in postfix order, an operand, a number or an operation
struct PostgresOrderedOperand {
	optional_ptr<const ParsedExpression> expr;
	int64_t number;
	bool is_operation;
};

//! A sum or a product in the order in which DuckDB computes it, without operands it is a NULL
struct PostgresOperationOrder {
	LogicalType type;
	vector<PostgresOrderedOperand> operands;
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
	//! Collect the names of a statement and decide whether its integer constants keep their type
	void CollectStatement(QueryNode &node);
	//! Mark the query of a statement when DuckDB computes its results for every row
	void SetComputedQuery(const QueryNode &node, bool plain_only);
	string WriteResultCast(const string &expr, idx_t column_index, bool integer_constant = false);
	string WriteResultCast(const string &expr, const LogicalType &type, bool integer_constant = false);
	//! Collect the types of the terms of a recursive CTE, false when the terms cannot be cast
	bool CollectTermTypes(const RecursiveCTENode &node, const identifier_set_t &table_names);
	string WriteTermCast(const string &expr_str, const LogicalType &source_type, const LogicalType &type);
	//! Whether the statement has a number or a sum that is written as DuckDB computes it
	bool HasComputedValues() const {
		return smallint_values || has_reordered_operation;
	}
	//! Whether DuckDB can run a statement that changes a table itself
	bool CanRunLocally(const QueryNode &node, const vector<unique_ptr<ParsedExpression>> &returning_list) const {
		return query_depth == 1 && returning_list.empty() && node.cte_map.map.empty();
	}
	//! Whether an expression has only columns of tables, whole numbers and sums, differences and products of them
	bool IsPlainArithmetic(const ParsedExpression &expr);
	//! Whether DuckDB binds an expression as a SMALLINT
	bool IsSmallint(const ParsedExpression &expr);
	bool IsSmallintInternal(const ParsedExpression &expr);
	//! Sums and products in the order in which DuckDB computes them, read from its rewrite of a probe
	void CollectOperation(const ParsedExpression &expr);
	void CollectReorderedOperations(const ParsedExpression &expr);
	bool TryCollectOrder(const ParsedExpression &expr, const string &name,
	                     const vector<const ParsedExpression *> &operations, bool tentative);
	string WriteReorderedOperation(const FunctionExpression &func, const PostgresOperationOrder &order);
	//! Whether the operations of an expression make it NULL when a column of a table is NULL
	bool IsNullWithColumn(const ParsedExpression &expr);
	//! Whether DuckDB has to compute an expression to find out whether it is NULL
	bool IsComputedForNull(const ParsedExpression &expr);
	//! Whether an expression is written behind a CASE that Postgres decides when it runs the statement
	bool IsGuarded(const ParsedExpression &expr);
	//! Whether Postgres reads a column when it runs the statement
	bool IsRowColumn(const ColumnRefExpression &colref);
	bool IsRowColumn(const TableRef &relation, const Identifier &name);
	idx_t ColumnNameIndex(const vector<Identifier> &names, const vector<Identifier> &relation_names);
	bool HasColumn(const TableRef &relation, const Identifier &name, const Identifier &column);
	//! Whether a number takes the SMALLINT type of another expression
	bool IsSmallintNumber(const ParsedExpression &expr, const ParsedExpression &typed_expr);
	//! The type DuckDB binds an expression at the current position in the query to - INVALID if unknown
	LogicalType InferType(const ParsedExpression &expr);
	LogicalType InferTypeInternal(const ParsedExpression &expr);
	//! Bind a probe query that evaluates an expression over the FROM clause of the enclosing SELECT, grouped by
	//! "groups" if given
	bool TryBindProbe(const ParsedExpression &expr, BoundStatement &bound, optional_ptr<GroupByNode> groups = nullptr);
	//! Whether DuckDB keeps the ORDER BY of an aggregate, as its result depends on the order of its rows
	bool IsOrderedAggregate(const FunctionExpression &func);
	//! Collect the keys of a window that DuckDB may skip, every key or those that depend on its other keys
	void CollectDependentKeys(const WindowExpression &window, bool every_key);
	//! The type of a column of a base table of an enclosing query (e.g. a correlated or a LATERAL reference)
	LogicalType InferOuterColumnType(const ColumnRefExpression &column_ref);
	//! The result types of a query (empty if they cannot be determined)
	vector<LogicalType> InferQueryTypes(const QueryNode &node);
	void CollectScopeTables(const TableRef &ref, vector<reference<const BaseTableRef>> &tables, bool &only_base_tables);
	//! The table a (base table) binding refers to at the current position in the query
	optional_ptr<TableCatalogEntry> FindBindingTable(const Identifier &binding);
	//! The table of the current scope that a column reference reads, if the reference names one
	optional_ptr<TableCatalogEntry> FindColumnTable(const ColumnRefExpression &colref);
	string WriteOrderingKey(const ParsedExpression &expr);
	//! "ordering" - whether the operands are ordered (e.g. <, BETWEEN), as opposed to compared for equality
	vector<string> WriteComparisonOperands(const vector<reference<const ParsedExpression>> &operands,
	                                       bool ordering = false);
	//! Write an expression that is ordered (ORDER BY key, operand of <, min, ...) - DuckDB orders strings
	//! byte-wise, so the C collation is pinned when the database collation orders them differently
	string WriteOrderedOperand(const string &expr_str, const LogicalType &type);
	string WriteOrderedExpression(const ParsedExpression &expr, bool typed = false,
	                              optional_ptr<const ParsedExpression> operation = nullptr);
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
	string WriteFirstTerm(const QueryNode &term);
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
	string WriteOrderList(const vector<OrderByNode> &orders, optional_ptr<const QueryNode> node = nullptr,
	                      bool skip_constants = false);

	string WriteTableRef(const TableRef &ref, bool lateral = false);
	string WriteTableAlias(const TableRef &ref);

	string WriteExpression(const ParsedExpression &expr);
	//! The Postgres type that an integer constant or a call with an INTEGER result in Postgres keeps, a constant
	//! above BIGINT follows the type of the operation
	string TypedConstantType(const ParsedExpression &expr, optional_ptr<const ParsedExpression> operation = nullptr);
	//! Write an operand whose integer constant keeps its type
	string WriteTypedExpression(const ParsedExpression &expr, optional_ptr<const ParsedExpression> operation = nullptr);
	string WriteExpressionList(const vector<unique_ptr<ParsedExpression>> &expressions, const string &separator = ", ",
	                           bool typed = false, optional_ptr<const ParsedExpression> operation = nullptr);
	string WriteArgumentList(const vector<FunctionArgument> &arguments);
	string WriteFunction(const FunctionExpression &func);
	//! Write a call, function is the expression of a scalar function or an aggregate and null for a window function
	string WriteFunctionCall(const string &function_name, const vector<FunctionArgument> &children, bool distinct,
	                         const string &order_by, optional_ptr<const FunctionExpression> function = nullptr);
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
	//! The query of the statement when DuckDB computes its results for every row that it returns
	optional_ptr<const QueryNode> computed_node;
	//! The query whose aggregates read the same rows in DuckDB and in Postgres
	optional_ptr<const QueryNode> aggregate_node;
	//! Whether only a result of plain arithmetic is computed, in the query of a statement and in one with a LIMIT
	bool plain_results = false;
	optional_ptr<const vector<LogicalType>> result_types;
	//! Whether the result is the columns of a view, which have the types that Postgres infers
	bool view_result = false;
	//! The terms of the recursive CTEs whose results are cast
	unordered_map<const QueryNode *, PostgresTermTypes> term_types;
	//! Whether a BIGINT constant keeps its type, not beside a recursive CTE whose terms are written as they are
	bool typed_constants = true;
	//! Whether the statement keeps its types, not one with an UHUGEINT constant
	bool typed_statement = true;
	//! Whether the statement has a SMALLINT column or a cast to SMALLINT
	bool smallint_values = false;
	//! Whether the statement has a sum or a product that DuckDB computes in another order
	bool has_reordered_operation = false;
	//! Whether Postgres can replace a column of the statement by a constant
	bool has_constant_column = false;
	bool guarded_columns = false;
	idx_t guarded_count = 0;
	//! Whether the columns that are written can repeat a key of a GROUP BY, and the expressions that repeat one
	bool key_columns = false;
	unordered_set<const ParsedExpression *> key_repeats;
	//! The CTE of each reference to one in the statement, and the CTEs that read themselves
	unordered_map<const BaseTableRef *, reference<const CommonTableExpressionInfo>> cte_references;
	unordered_set<const CommonTableExpressionInfo *> self_reading_ctes;
	unordered_set<const ParsedExpression *> collected_operations;
	//! Whether the probe of a sum or a product is grouped like the query
	bool key_operands = true;
	//! Whether DuckDB has folded an aggregate of the computed query away
	bool folded_aggregate = false;
	//! Whether a sum that DuckDB folds is written
	bool folded_sums = true;
	//! Whether a sum or a product whose order cannot be written ends the pushdown of the statement
	bool order_required = true;
	//! Whether DuckDB can run the UPDATE that is written itself
	bool has_local_fallback = false;
	//! Whether a number takes the type of a SMALLINT beside it, in a result that DuckDB computes for every row
	bool smallint_numbers = false;
	//! Whether a number takes the type of a SMALLINT beside it in the arguments of an aggregate
	bool aggregate_numbers = false;
	//! Whether the expression is in a CASE or a COALESCE with a text outside the SMALLINT range
	bool wide_text = false;
	//! Whether DuckDB may know the rows of the SELECT as unique, behind a GROUP BY or a derived table
	bool unique_rows = false;
	//! Whether DuckDB can drop the keys of an ORDER BY behind its first key
	bool dropped_keys = false;
	//! The keys of the windows that DuckDB does not compute
	unordered_set<const ParsedExpression *> dependent_keys;
	unordered_map<const ParsedExpression *, bool> smallint_cache;
	unordered_map<const ParsedExpression *, bool> row_result_cache;
	//! The operations of sums and products, each with the outermost one when DuckDB computes them in another order
	unordered_map<const ParsedExpression *, const ParsedExpression *> reordered_operations;
	unordered_map<const ParsedExpression *, PostgresOperationOrder> reordered_operands;
	//! The operations of the sums and products that are written as before
	unordered_set<const ParsedExpression *> unordered_operations;
	//! Whether a constant above BIGINT and the value of an aggregate or a window function keep their type
	bool typed_values = true;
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
