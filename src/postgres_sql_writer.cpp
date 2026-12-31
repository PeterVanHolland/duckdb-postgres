#include "postgres_sql_writer.hpp"

#include "duckdb.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/catalog/catalog_search_path.hpp"
#include "duckdb/catalog/entry_lookup_info.hpp"
#include "duckdb/common/optional_idx.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/main/client_data.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/settings.hpp"
#include "duckdb/parser/expression/between_expression.hpp"
#include "duckdb/parser/expression/case_expression.hpp"
#include "duckdb/parser/expression/cast_expression.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/expression/comparison_expression.hpp"
#include "duckdb/parser/expression/conjunction_expression.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/expression/operator_expression.hpp"
#include "duckdb/parser/expression/star_expression.hpp"
#include "duckdb/parser/expression/subquery_expression.hpp"
#include "duckdb/parser/expression/window_expression.hpp"
#include "duckdb/parser/parsed_expression_iterator.hpp"
#include "duckdb/parser/constraints/unique_constraint.hpp"
#include "duckdb/parser/expression/default_expression.hpp"
#include "duckdb/parser/query_node/delete_query_node.hpp"
#include "duckdb/parser/query_node/insert_query_node.hpp"
#include "duckdb/parser/query_node/merge_query_node.hpp"
#include "duckdb/parser/statement/merge_into_statement.hpp"
#include "duckdb/parser/query_node/recursive_cte_node.hpp"
#include "duckdb/parser/query_node/update_query_node.hpp"
#include "duckdb/parser/statement/alter_statement.hpp"
#include "duckdb/parser/statement/create_statement.hpp"
#include "duckdb/parser/statement/drop_statement.hpp"
#include "duckdb/parser/statement/insert_statement.hpp"
#include "duckdb/parser/parsed_data/alter_table_info.hpp"
#include "duckdb/parser/parsed_data/create_schema_info.hpp"
#include "duckdb/parser/parsed_data/create_table_info.hpp"
#include "duckdb/parser/parsed_data/create_view_info.hpp"
#include "duckdb/parser/parsed_data/drop_info.hpp"
#include "duckdb/planner/operator/logical_create_table.hpp"
#include "duckdb/planner/parsed_data/bound_create_table_info.hpp"
#include "storage/postgres_table_set.hpp"
#include "storage/postgres_transaction.hpp"
#include "duckdb/parser/statement/update_statement.hpp"
#include "duckdb/parser/query_node/select_node.hpp"
#include "duckdb/parser/query_node/set_operation_node.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/parser/tableref/basetableref.hpp"
#include "duckdb/parser/tableref/joinref.hpp"
#include "duckdb/parser/tableref/pivotref.hpp"
#include "duckdb/parser/tableref/emptytableref.hpp"
#include "duckdb/parser/tableref/expressionlistref.hpp"
#include "duckdb/parser/tableref/table_function_ref.hpp"
#include "duckdb/parser/tableref/subqueryref.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/expression/bound_comparison_expression.hpp"

#include "duckdb/common/type_visitor.hpp"
#include "postgres_utils.hpp"
#include "storage/postgres_table_entry.hpp"
#include "storage/postgres_capabilities.hpp"
#include "storage/postgres_catalog.hpp"

namespace duckdb {

PostgresSQLWriter::PostgresSQLWriter(ClientContext &context, PostgresCatalog &catalog)
    : context(context), catalog(catalog) {
	left_tables.emplace_back();
}

PostgresWriterResult PostgresSQLWriter::WriteQuery(ClientContext &context, PostgresCatalog &catalog, QueryNode &node,
                                                   optional_ptr<const vector<LogicalType>> result_types) {
	PostgresSQLWriter writer(context, catalog);
	writer.CollectNames(node);
	writer.CollectResultNodes(node);
	writer.result_types = result_types;
	PostgresWriterResult result;
	result.sql = writer.WriteQueryNode(node);
	result.requires_time_zone = writer.requires_time_zone;
	if (writer.requires_iso_date_style) {
		// reverted at the end of the transaction
		result.preliminary_queries.push_back("SET LOCAL DateStyle = 'ISO'");
	}
	return result;
}

//===--------------------------------------------------------------------===//
// Local binding
//===--------------------------------------------------------------------===//
using PostgresTableCallback = std::function<void(BaseTableRef &ref)>;

static void PostgresEnumerateTablesNode(QueryNode &node, const identifier_set_t &outer_ctes,
                                        const PostgresTableCallback &callback);

static void PostgresEnumerateTablesExpr(ParsedExpression &expr, const identifier_set_t &ctes,
                                        const PostgresTableCallback &callback) {
	if (expr.GetExpressionClass() == ExpressionClass::SUBQUERY) {
		PostgresEnumerateTablesNode(*expr.Cast<SubqueryExpression>().SubqueryMutable()->node, ctes, callback);
	}
	ParsedExpressionIterator::EnumerateChildren(
	    expr, [&](ParsedExpression &child) { PostgresEnumerateTablesExpr(child, ctes, callback); });
}

static void PostgresEnumerateTablesRef(TableRef &ref, const identifier_set_t &ctes,
                                       const PostgresTableCallback &callback) {
	auto expr_callback = [&](unique_ptr<ParsedExpression> &child) {
		PostgresEnumerateTablesExpr(*child, ctes, callback);
	};
	switch (ref.type) {
	case TableReferenceType::BASE_TABLE: {
		auto &base = ref.Cast<BaseTableRef>();
		auto &name = base.GetQualifiedName();
		if (name.Path().size() == 1 && ctes.count(name.Name()) > 0) {
			// a reference to a CTE that is visible at this position
			return;
		}
		callback(base);
		return;
	}
	case TableReferenceType::JOIN: {
		auto &join = ref.Cast<JoinRef>();
		PostgresEnumerateTablesRef(*join.left, ctes, callback);
		PostgresEnumerateTablesRef(*join.right, ctes, callback);
		if (join.condition) {
			expr_callback(join.condition);
		}
		return;
	}
	case TableReferenceType::SUBQUERY:
		PostgresEnumerateTablesNode(*ref.Cast<SubqueryRef>().subquery->node, ctes, callback);
		return;
	case TableReferenceType::PIVOT: {
		auto &pivot = ref.Cast<PivotRef>();
		PostgresEnumerateTablesRef(*pivot.source, ctes, callback);
		for (auto &aggregate : pivot.aggregates) {
			expr_callback(aggregate);
		}
		return;
	}
	default:
		// the remaining table references do not contain other table references
		ParsedExpressionIterator::EnumerateTableRefChildren(ref, expr_callback);
		return;
	}
}

//! Enumerates the base table references of a query node, with the CTEs that are visible at each position -
//! a CTE is visible in the query that defines it, in the CTEs defined after it, and in itself if it is recursive
static void PostgresEnumerateTablesNode(QueryNode &node, const identifier_set_t &outer_ctes,
                                        const PostgresTableCallback &callback) {
	identifier_set_t ctes = outer_ctes;
	for (auto &cte : node.cte_map.map) {
		if (cte.second->query_node) {
			auto cte_ctes = ctes;
			if (cte.second->query_node->type == QueryNodeType::RECURSIVE_CTE_NODE) {
				cte_ctes.insert(cte.first);
			}
			PostgresEnumerateTablesNode(*cte.second->query_node, cte_ctes, callback);
		}
		ctes.insert(cte.first);
	}
	auto expr_callback = [&](unique_ptr<ParsedExpression> &child) {
		PostgresEnumerateTablesExpr(*child, ctes, callback);
	};
	auto ref_callback = [&](unique_ptr<TableRef> &ref) {
		if (ref) {
			PostgresEnumerateTablesRef(*ref, ctes, callback);
		}
	};
	auto set_info_callback = [&](unique_ptr<UpdateSetInfo> &set_info) {
		if (!set_info) {
			return;
		}
		for (auto &expr : set_info->expressions) {
			expr_callback(expr);
		}
		if (set_info->condition) {
			expr_callback(set_info->condition);
		}
	};
	switch (node.type) {
	case QueryNodeType::SELECT_NODE: {
		auto &select = node.Cast<SelectNode>();
		for (auto &expr : select.select_list) {
			expr_callback(expr);
		}
		for (auto &expr : select.groups.group_expressions) {
			expr_callback(expr);
		}
		if (select.where_clause) {
			expr_callback(select.where_clause);
		}
		if (select.having) {
			expr_callback(select.having);
		}
		if (select.qualify) {
			expr_callback(select.qualify);
		}
		ref_callback(select.from_table);
		break;
	}
	case QueryNodeType::SET_OPERATION_NODE:
		for (auto &child : node.Cast<SetOperationNode>().children) {
			PostgresEnumerateTablesNode(*child, ctes, callback);
		}
		break;
	case QueryNodeType::RECURSIVE_CTE_NODE: {
		auto &recursive = node.Cast<RecursiveCTENode>();
		PostgresEnumerateTablesNode(*recursive.left, ctes, callback);
		PostgresEnumerateTablesNode(*recursive.right, ctes, callback);
		break;
	}
	case QueryNodeType::UPDATE_QUERY_NODE: {
		auto &update = node.Cast<UpdateQueryNode>();
		ref_callback(update.table);
		ref_callback(update.from_table);
		set_info_callback(update.set_info);
		for (auto &expr : update.returning_list) {
			expr_callback(expr);
		}
		break;
	}
	case QueryNodeType::DELETE_QUERY_NODE: {
		auto &del = node.Cast<DeleteQueryNode>();
		ref_callback(del.table);
		for (auto &using_clause : del.using_clauses) {
			ref_callback(using_clause);
		}
		if (del.condition) {
			expr_callback(del.condition);
		}
		for (auto &expr : del.returning_list) {
			expr_callback(expr);
		}
		break;
	}
	case QueryNodeType::INSERT_QUERY_NODE: {
		auto &insert = node.Cast<InsertQueryNode>();
		if (insert.select_statement) {
			PostgresEnumerateTablesNode(*insert.select_statement->node, ctes, callback);
		}
		ref_callback(insert.table_ref);
		for (auto &expr : insert.returning_list) {
			expr_callback(expr);
		}
		if (insert.on_conflict_info) {
			set_info_callback(insert.on_conflict_info->set_info);
			if (insert.on_conflict_info->condition) {
				expr_callback(insert.on_conflict_info->condition);
			}
		}
		break;
	}
	case QueryNodeType::MERGE_QUERY_NODE: {
		auto &merge = node.Cast<MergeQueryNode>();
		ref_callback(merge.target);
		ref_callback(merge.source);
		if (merge.join_condition) {
			expr_callback(merge.join_condition);
		}
		for (auto &entry : merge.actions) {
			for (auto &action : entry.second) {
				if (action->condition) {
					expr_callback(action->condition);
				}
				set_info_callback(action->update_info);
				for (auto &expr : action->expressions) {
					expr_callback(expr);
				}
			}
		}
		for (auto &expr : merge.returning_list) {
			expr_callback(expr);
		}
		break;
	}
	default:
		throw NotImplementedException("PostgresSQLWriter: query node type not supported for table enumeration");
	}
	ParsedExpressionIterator::EnumerateQueryNodeModifiers(node, expr_callback);
}

void PostgresSQLWriter::EnumerateTables(QueryNode &node, const std::function<void(BaseTableRef &ref)> &callback) {
	PostgresEnumerateTablesNode(node, identifier_set_t(), callback);
}

void PostgresSQLWriter::EnumerateExpressions(QueryNode &node,
                                             const std::function<void(ParsedExpression &expr)> &callback) {
	// the call of a table function is visited like an expression
	unordered_set<const ParsedExpression *> table_functions;
	ParsedExpressionIterator::EnumerateQueryNodeChildren(
	    node, [](unique_ptr<ParsedExpression> &) {},
	    [&](TableRef &ref) {
		    if (ref.type == TableReferenceType::TABLE_FUNCTION) {
			    table_functions.insert(ref.Cast<TableFunctionRef>().function.get());
		    }
	    });
	ParsedExpressionIterator::EnumerateQueryNodeChildren(
	    node,
	    [&](unique_ptr<ParsedExpression> &child) {
		    if (table_functions.count(child.get()) > 0) {
			    ParsedExpressionIterator::EnumerateChildren(*child, callback);
		    } else {
			    callback(*child);
		    }
	    },
	    [](TableRef &) {});
}

void PostgresSQLWriter::QualifyTables(QueryNode &node, const Identifier &catalog_name) {
	if (node.type == QueryNodeType::INSERT_QUERY_NODE) {
		auto &insert = node.Cast<InsertQueryNode>();
		vector<Identifier> schema_path;
		if (!insert.qualified_name.Schema().empty()) {
			schema_path.push_back(insert.qualified_name.Schema());
		}
		insert.qualified_name =
		    QualifiedName::FromCatalogSchema(catalog_name, std::move(schema_path), insert.qualified_name.Name());
		if (insert.table_ref && insert.table_ref->type == TableReferenceType::BASE_TABLE) {
			// the catalog name is only stripped from the qualified name of the INSERT target
			insert.table_ref->Cast<BaseTableRef>().SetQualifiedName(insert.qualified_name);
		}
	}
	EnumerateTables(node, [&](BaseTableRef &base) {
		auto &name = base.GetQualifiedName();
		if (name.Path().size() > 2) {
			return;
		}
		vector<Identifier> schema_path;
		if (!name.Schema().empty()) {
			schema_path.push_back(name.Schema());
		}
		base.SetQualifiedName(QualifiedName::FromCatalogSchema(catalog_name, std::move(schema_path), name.Name()));
	});
}

//! The name of a table, a subquery or a function in a FROM clause, empty if it has none
static Identifier PostgresTableName(const TableRef &ref) {
	if (!ref.alias.empty()) {
		return ref.alias;
	}
	switch (ref.type) {
	case TableReferenceType::BASE_TABLE:
		return ref.Cast<BaseTableRef>().Table();
	case TableReferenceType::TABLE_FUNCTION:
		return ref.Cast<TableFunctionRef>().function->Cast<FunctionExpression>().FunctionName();
	default:
		return Identifier();
	}
}

//! The table, subquery or function with a name in a FROM clause that also passes the filter
static optional_ptr<const TableRef> PostgresFindTable(
    const TableRef &ref, const Identifier &name,
    const std::function<bool(const TableRef &)> &filter = [](const TableRef &) { return true; }) {
	if (ref.type == TableReferenceType::JOIN) {
		auto &join = ref.Cast<JoinRef>();
		auto result = PostgresFindTable(*join.left, name, filter);
		// only the condition of a SEMI or ANTI join sees its right side
		bool has_right = join.type != JoinType::SEMI && join.type != JoinType::ANTI;
		return result || !has_right ? result : PostgresFindTable(*join.right, name, filter);
	}
	return PostgresTableName(ref) == name && filter(ref) ? &ref : nullptr;
}

static optional_ptr<const TableRef> PostgresFindTable(
    const vector<reference<const unique_ptr<TableRef>>> &tables, const Identifier &name,
    const std::function<bool(const TableRef &)> &filter = [](const TableRef &) { return true; }) {
	for (auto &table : tables) {
		auto result = PostgresFindTable(*table.get(), name, filter);
		if (result) {
			return result;
		}
	}
	return nullptr;
}

//! Whether a table is on the left side of a SEMI or ANTI join, which is written as a subquery with its name
static bool PostgresIsSemiJoinTable(const TableRef &ref, const TableRef &table) {
	if (ref.type != TableReferenceType::JOIN) {
		return false;
	}
	auto &join = ref.Cast<JoinRef>();
	if (join.type == JoinType::SEMI || join.type == JoinType::ANTI) {
		return join.left.get() == &table;
	}
	return PostgresIsSemiJoinTable(*join.left, table) || PostgresIsSemiJoinTable(*join.right, table);
}

//! Gives the condition of a join the tables of the join, the ones on its left are those of an outer query
class PostgresJoinScope {
public:
	PostgresJoinScope(vector<vector<reference<const unique_ptr<TableRef>>>> &table_scopes, const JoinRef &join)
	    : table_scopes(table_scopes), scope_count(table_scopes.size() + 1) {
		table_scopes.push_back({join.left, join.right});
	}
	~PostgresJoinScope() {
		// an exception can leave other scopes behind
		if (scope_count == table_scopes.size()) {
			table_scopes.pop_back();
		}
	}

private:
	vector<vector<reference<const unique_ptr<TableRef>>>> &table_scopes;
	idx_t scope_count;
};

void PostgresSQLWriter::CollectScopeTables(const TableRef &ref, vector<reference<const BaseTableRef>> &tables,
                                           bool &only_base_tables) {
	switch (ref.type) {
	case TableReferenceType::BASE_TABLE:
		if (IsCTEReference(ref.Cast<BaseTableRef>())) {
			only_base_tables = false;
		} else {
			tables.push_back(ref.Cast<BaseTableRef>());
		}
		break;
	case TableReferenceType::JOIN: {
		auto &join = ref.Cast<JoinRef>();
		bool has_right = join.type != JoinType::SEMI && join.type != JoinType::ANTI;
		if (!has_right || !join.using_columns.empty() || join.ref_type == JoinRefType::NATURAL) {
			// the bindings of the join differ from the bindings of the joined tables
			only_base_tables = false;
		}
		CollectScopeTables(*join.left, tables, only_base_tables);
		if (has_right) {
			CollectScopeTables(*join.right, tables, only_base_tables);
		}
		break;
	}
	default:
		only_base_tables = false;
		break;
	}
}

optional_ptr<TableCatalogEntry> PostgresSQLWriter::FindBindingTable(const Identifier &binding) {
	return FindBindingTable(Identifier(), binding);
}

optional_ptr<TableCatalogEntry> PostgresSQLWriter::FindBindingTable(const Identifier &schema,
                                                                    const Identifier &binding) {
	for (idx_t i = table_scopes.size(); i > 0; i--) {
		auto ref = FindSchemaTable(table_scopes[i - 1], schema, binding, i);
		if (ref) {
			// a subquery, a CTE or a function hides the tables of the outer queries
			bool is_table =
			    ref->type == TableReferenceType::BASE_TABLE && !IsCTEReference(ref->Cast<BaseTableRef>(), i);
			return is_table ? LookupTable(ref->Cast<BaseTableRef>()) : nullptr;
		}
	}
	// e.g. a reference to a table in an outer query of a subquery in the FROM clause
	auto entry = binding_tables.find(binding.GetIdentifierName());
	if (schema.empty() && entry != binding_tables.end()) {
		return &entry->second.get();
	}
	return nullptr;
}

optional_ptr<TableCatalogEntry> PostgresSQLWriter::FindColumnTable(const ColumnRefExpression &colref) {
	if (table_scopes.empty()) {
		return nullptr;
	}
	auto &names = colref.ColumnNames();
	vector<reference<const BaseTableRef>> tables;
	bool only_base_tables = true;
	for (auto &table_ref : table_scopes.back()) {
		if (table_ref.get()) {
			CollectScopeTables(*table_ref.get(), tables, only_base_tables);
		}
	}
	optional_ptr<TableCatalogEntry> found;
	idx_t matches = 0;
	for (auto &base : tables) {
		auto table = LookupTable(base.get());
		if (!table) {
			only_base_tables = false;
			continue;
		}
		auto binding = base.get().alias.empty() ? base.get().Table() : base.get().alias;
		if (names.size() == 1 && table->ColumnExists(names[0])) {
			found = table;
			matches++;
		} else if (names.size() == 2 && names[0] == binding && table->ColumnExists(names[1])) {
			return table;
		}
	}
	return names.size() == 1 && only_base_tables && matches == 1 ? found : nullptr;
}

LogicalType PostgresSQLWriter::InferType(const ParsedExpression &expr) {
	if (writes_view) {
		InferViewType(expr);
	}
	auto result = InferTypeInternal(expr);
	if (result.id() == LogicalTypeId::TIMESTAMP_TZ || result.id() == LogicalTypeId::TIME_TZ) {
		requires_time_zone = true;
	}
	return result;
}

LogicalType PostgresSQLWriter::InferTypeInternal(const ParsedExpression &expr) {
	if (expr.GetExpressionClass() == ExpressionClass::CONSTANT) {
		return expr.Cast<ConstantExpression>().GetLiteral().ToValue().type();
	}
	if (expr.GetExpressionClass() == ExpressionClass::COLUMN_REF && !table_scopes.empty()) {
		// fast path: a column of one of the base tables in scope
		auto &colref = expr.Cast<ColumnRefExpression>();
		auto &names = colref.ColumnNames();
		if (names.size() == 1 && on_conflict_target && query_depth == on_conflict_depth &&
		    on_conflict_target->ColumnExists(names[0])) {
			// unqualified columns in ON CONFLICT DO UPDATE refer to the existing row
			return on_conflict_target->GetColumn(names[0]).Type();
		}
		auto table = FindColumnTable(colref);
		if (table) {
			return table->GetColumn(names.back()).Type();
		}
	}
	interval_t interval;
	if (PostgresCapabilities::TryGetIntervalLiteral(expr, interval)) {
		return LogicalType::INTERVAL;
	}
	auto entry = type_cache.find(&expr);
	if (entry != type_cache.end()) {
		return entry->second;
	}
	// bind a probe query that evaluates the expression over the FROM clause of the enclosing SELECT
	auto probe = make_uniq<SelectNode>();
	probe->select_list.push_back(expr.Copy());
	if (!table_scopes.empty()) {
		for (auto &table : table_scopes.back()) {
			auto table_copy = table.get()->Copy();
			if (!probe->from_table) {
				probe->from_table = std::move(table_copy);
				continue;
			}
			auto join = make_uniq<JoinRef>(JoinRefType::CROSS);
			join->left = std::move(probe->from_table);
			join->right = std::move(table_copy);
			probe->from_table = std::move(join);
		}
	}
	if (!probe->from_table) {
		probe->from_table = make_uniq<EmptyTableRef>();
	}
	for (idx_t i = cte_scopes.size(); i > 0; i--) {
		// inner CTEs shadow outer ones - insert those first
		for (auto &cte : cte_scopes[i - 1].get().map) {
			probe->cte_map.map.insert(cte.first, cte.second->Copy());
		}
	}
	QualifyTables(*probe, catalog.GetName());
	LogicalType result = LogicalType::INVALID;
	try {
		auto binder = Binder::CreateBinder(context);
		auto bound = binder->Bind(*probe);
		if (bound.types.size() == 1) {
			result = bound.types[0];
		}
	} catch (std::exception &) {
		// e.g. a correlated column reference or a reference to a select-list alias
	}
	if (result.id() == LogicalTypeId::INVALID && expr.GetExpressionClass() == ExpressionClass::COLUMN_REF) {
		result = InferOuterColumnType(expr.Cast<ColumnRefExpression>());
	}
	type_cache[&expr] = result;
	return result;
}

vector<LogicalType> PostgresSQLWriter::InferQueryTypes(const QueryNode &node) {
	vector<Identifier> names;
	return InferQueryTypes(node, names);
}

vector<LogicalType> PostgresSQLWriter::InferQueryTypes(const QueryNode &node, vector<Identifier> &names) {
	auto probe = node.Copy();
	if (writes_view && (!cte_scopes.empty() || !table_scopes.empty())) {
		return InferViewQueryTypes(*probe, table_scopes.size(), names);
	}
	probe->modifiers.clear();
	for (idx_t i = cte_scopes.size(); i > 0; i--) {
		for (auto &cte : cte_scopes[i - 1].get().map) {
			if (probe->cte_map.map.find(cte.first) == probe->cte_map.map.end()) {
				probe->cte_map.map.insert(cte.first, cte.second->Copy());
			}
		}
	}
	QualifyTables(*probe, catalog.GetName());
	try {
		auto binder = Binder::CreateBinder(context);
		auto bound = binder->Bind(*probe);
		names = std::move(bound.names);
		return std::move(bound.types);
	} catch (std::exception &) {
		// e.g. a correlated column reference
		return vector<LogicalType>();
	}
}

LogicalType PostgresSQLWriter::InferOuterColumnType(const ColumnRefExpression &column_ref) {
	auto &names = column_ref.ColumnNames();
	if (names.size() == 2) {
		auto table = FindBindingTable(names[0]);
		if (table && table->ColumnExists(names[1])) {
			return table->GetColumn(names[1]).Type();
		}
		if (!table && binding_tables.count(names[0].GetIdentifierName()) > 0) {
			// a subquery has the name of a table
			InferViewType(column_ref);
			return type_cache[&column_ref];
		}
		return LogicalType::INVALID;
	}
	if (names.size() != 1 || table_scopes.size() < 2) {
		return LogicalType::INVALID;
	}
	// a correlated reference - the innermost enclosing query that has the column decides
	for (idx_t i = table_scopes.size() - 1; i > 0; i--) {
		vector<reference<const BaseTableRef>> tables;
		bool only_base_tables = true;
		for (auto &table_ref : table_scopes[i - 1]) {
			if (table_ref.get()) {
				CollectScopeTables(*table_ref.get(), tables, only_base_tables);
			}
		}
		optional_ptr<TableCatalogEntry> found;
		idx_t matches = 0;
		for (auto &base : tables) {
			auto table = LookupTable(base.get());
			if (!table) {
				only_base_tables = false;
				continue;
			}
			if (table->ColumnExists(names[0])) {
				found = table;
				matches++;
			}
		}
		if (matches == 1) {
			// the query was bound by DuckDB - the reference is not ambiguous
			return found->GetColumn(names[0]).Type();
		}
		if (matches > 1 || !only_base_tables) {
			// the column might be defined by a subquery of this scope
			return LogicalType::INVALID;
		}
	}
	return LogicalType::INVALID;
}

//===--------------------------------------------------------------------===//
// Identifier spelling
//===--------------------------------------------------------------------===//
void PostgresSQLWriter::AddCatalogColumnName(const string &name) {
	catalog_columns.insert(name);
	AddCatalogName(name);
}

void PostgresSQLWriter::AddCatalogName(const string &name) {
	if (ambiguous_identifiers.count(name) > 0) {
		return;
	}
	auto entry = identifier_spelling.find(name);
	if (entry == identifier_spelling.end() || (writes_view && query_names.erase(name) > 0)) {
		identifier_spelling[name] = name;
	} else if (entry->second != name) {
		// e.g. a table with both a column "a" and a column "A"
		identifier_spelling.erase(entry);
		ambiguous_identifiers.insert(name);
	}
}

void PostgresSQLWriter::AddQueryName(const Identifier &name) {
	// an absent name (e.g. the alias of an unaliased expression or table) is unset, it has no name to read
	if (name.empty()) {
		return;
	}
	auto &str = name.GetIdentifierName();
	if (ambiguous_identifiers.count(str) > 0) {
		return;
	}
	// names defined in the query (aliases, CTE names, ...) never override catalog names - the first
	// spelling wins
	if (identifier_spelling.find(str) == identifier_spelling.end()) {
		identifier_spelling[str] = str;
		query_names.insert(str);
	}
}

optional_ptr<TableCatalogEntry> PostgresSQLWriter::LookupTable(const BaseTableRef &ref) {
	return LookupTable(ref.GetQualifiedName());
}

optional_ptr<TableCatalogEntry> PostgresSQLWriter::LookupTable(const QualifiedName &qualified_name) {
	if (qualified_name.Path().size() > 2) {
		// the catalog name has been stripped by the optimizer, nested schemas are not supported
		return nullptr;
	}
	Identifier schema_name = qualified_name.Schema();
	if (schema_name.empty()) {
		auto default_schema = catalog.GetDefaultSchema();
		schema_name = default_schema ? *default_schema : Identifier("public");
	}
	EntryLookupInfo lookup(CatalogType::TABLE_ENTRY,
	                       QualifiedName(catalog.GetName(), schema_name, qualified_name.Name()));
	auto entry = Catalog::GetEntry(context, lookup, OnEntryNotFound::RETURN_NULL);
	if (!entry || entry->type != CatalogType::TABLE_ENTRY) {
		return nullptr;
	}
	return &entry->Cast<TableCatalogEntry>();
}

static string PostgresColumnAlias(const string &name, idx_t index);
static bool PostgresHasColumn(const ParsedExpression &expr);
static bool PostgresIsAggregateCall(const ParsedExpression &expr);
static bool PostgresIsColumn(const string &sql);
static unique_ptr<SelectNode> PostgresCreateProbe(unique_ptr<ParsedExpression> expr,
                                                  const vector<reference<const unique_ptr<TableRef>>> &tables,
                                                  unique_ptr<TableRef> from_table);
static void PostgresNameSubqueries(QueryNode &node);

//! Gives the subqueries without an alias in a FROM clause the names that they have in DuckDB
static void PostgresNameSubqueries(TableRef &ref, idx_t &index) {
	if (ref.type == TableReferenceType::JOIN) {
		auto &join = ref.Cast<JoinRef>();
		PostgresNameSubqueries(*join.left, index);
		PostgresNameSubqueries(*join.right, index);
	} else if (ref.type == TableReferenceType::SUBQUERY) {
		PostgresNameSubqueries(*ref.Cast<SubqueryRef>().subquery->node);
		if (ref.alias.empty()) {
			index++;
			ref.alias = Identifier(index > 1 ? "unnamed_subquery" + to_string(index) : "unnamed_subquery");
		}
	}
}

static void PostgresNameSubqueries(QueryNode &node) {
	for (auto &cte : node.cte_map.map) {
		PostgresNameSubqueries(*cte.second->query_node);
	}
	if (node.type == QueryNodeType::SELECT_NODE) {
		auto &select = node.Cast<SelectNode>();
		for (idx_t i = 0; i < select.select_list.size(); i++) {
			auto &expr = *select.select_list[i];
			if (expr.HasSubquery()) {
				// the name has the tables of the subquery as the user wrote them
				expr.SetAlias(Identifier(PostgresColumnAlias(expr.GetName().GetIdentifierName(), i)));
			}
		}
		idx_t index = 0;
		PostgresNameSubqueries(*select.from_table, index);
	} else if (node.type == QueryNodeType::SET_OPERATION_NODE) {
		for (auto &child : node.Cast<SetOperationNode>().children) {
			PostgresNameSubqueries(*child);
		}
	} else if (node.type == QueryNodeType::RECURSIVE_CTE_NODE) {
		auto &recursive = node.Cast<RecursiveCTENode>();
		PostgresNameSubqueries(*recursive.left);
		PostgresNameSubqueries(*recursive.right);
	}
}

bool PostgresSQLWriter::IsCTEReference(const BaseTableRef &ref) {
	return IsCTEReference(ref, DConstants::INVALID_INDEX);
}

bool PostgresSQLWriter::IsCTEReference(const BaseTableRef &ref, idx_t table_scope_count) {
	if (ref.GetQualifiedName().Path().size() > 1) {
		return false;
	}
	for (auto &scope : cte_scopes) {
		if (cte_positions[&scope.get()].table_scope_count < table_scope_count &&
		    scope.get().map.find(ref.Table()) != scope.get().map.end()) {
			return true;
		}
	}
	return false;
}

void PostgresSQLWriter::CollectNames(ParsedExpression &expr) {
	AddQueryName(expr.GetAlias());
	if (expr.GetExpressionClass() == ExpressionClass::SUBQUERY) {
		auto &subquery = expr.Cast<SubqueryExpression>();
		CollectNames(*subquery.SubqueryMutable()->node);
	}
	if (writes_view && expr.GetExpressionClass() == ExpressionClass::CAST) {
		auto type = PostgresCapabilities::ResolveType(expr.Cast<CastExpression>().TargetType());
		may_have_float = may_have_float || type.id() == LogicalTypeId::FLOAT;
	}
	ParsedExpressionIterator::EnumerateChildren(expr, [&](ParsedExpression &child) { CollectNames(child); });
}

void PostgresSQLWriter::CollectNames(TableRef &ref) {
	AddQueryName(ref.alias);
	if (!ref.alias.empty()) {
		table_bindings.insert(ref.alias.GetIdentifierName());
	} else if (ref.type == TableReferenceType::BASE_TABLE) {
		table_bindings.insert(ref.Cast<BaseTableRef>().Table().GetIdentifierName());
	} else if (ref.type == TableReferenceType::TABLE_FUNCTION &&
	           ref.Cast<TableFunctionRef>().function->GetExpressionClass() == ExpressionClass::FUNCTION) {
		// the single column of the table function is named after the function
		table_bindings.insert(
		    ref.Cast<TableFunctionRef>().function->Cast<FunctionExpression>().FunctionName().GetIdentifierName());
	} else if (ref.type == TableReferenceType::EXPRESSION_LIST) {
		table_bindings.insert("valueslist");
	}
	for (auto &alias : ref.column_name_alias) {
		AddQueryName(alias);
		has_column_aliases = true;
	}
	if (ref.type == TableReferenceType::TABLE_FUNCTION && !ref.alias.empty() && ref.column_name_alias.empty() &&
	    ref.Cast<TableFunctionRef>().function->GetExpressionClass() == ExpressionClass::FUNCTION) {
		// DuckDB names the column of an aliased table function after the function and the alias, Postgres only
		// after the alias
		auto &function_name = ref.Cast<TableFunctionRef>().function->Cast<FunctionExpression>().FunctionName();
		table_function_aliases[ref.alias.GetIdentifierName()] = function_name.GetIdentifierName();
	}
	if (writes_view && ref.type == TableReferenceType::TABLE_FUNCTION) {
		auto &table_function = ref.Cast<TableFunctionRef>();
		auto &function_name = table_function.function->Cast<FunctionExpression>().FunctionName();
		if (ref.column_name_alias.empty()) {
			view_table_functions.emplace_back(ref.alias.empty() ? function_name : ref.alias, function_name);
		}
		if (table_function.with_ordinality == OrdinalityType::WITH_ORDINALITY) {
			AddQueryName(Identifier("ordinality"));
		}
	}
	// all tables of a view have a schema, a name without one is a CTE
	if (ref.type == TableReferenceType::BASE_TABLE &&
	    (!writes_view || ref.Cast<BaseTableRef>().GetQualifiedName().Path().size() > 1)) {
		auto table = LookupTable(ref.Cast<BaseTableRef>());
		if (table) {
			AddTableNames(*table);
			auto binding = ref.alias.empty() ? ref.Cast<BaseTableRef>().Table() : ref.alias;
			binding_tables.emplace(binding.GetIdentifierName(), *table);
		}
	}
}

static string PostgresNativeColumnType(TableCatalogEntry &table, const ColumnDefinition &column, bool &known);

//! DuckDB reads some Postgres types as different types (e.g. JSONB or INET as VARCHAR, unconstrained NUMERIC as DOUBLE)
//! - references to these columns are cast to the type DuckDB reads them as, so they behave the same
static string PostgresColumnReadType(TableCatalogEntry &table, const ColumnDefinition &column) {
	auto &pg_table = table.Cast<PostgresTableEntry>();
	auto index = column.Logical().index;
	if (index < pg_table.postgres_types.size() &&
	    pg_table.postgres_types[index].info == PostgresTypeAnnotation::NUMERIC_AS_DOUBLE) {
		return "DOUBLE PRECISION";
	}
	if (column.Type().id() == LogicalTypeId::VARCHAR) {
		bool known;
		if (!PostgresNativeColumnType(table, column, known).empty()) {
			return "TEXT";
		}
	}
	return string();
}

void PostgresSQLWriter::AddTableNames(TableCatalogEntry &table) {
	AddCatalogName(table.ParentSchema().name.GetIdentifierName());
	AddCatalogName(table.name.GetIdentifierName());
	auto &pg_table = table.Cast<PostgresTableEntry>();
	for (auto &column : table.GetColumns().Logical()) {
		auto &name = column.Name().GetIdentifierName();
		auto index = column.Logical().index;
		if (TypeVisitor::Contains(column.Type(), [](const LogicalType &type) {
			    return type.id() == LogicalTypeId::TIMESTAMP_TZ || type.id() == LogicalTypeId::TIME_TZ;
		    })) {
			// operations on the column depend on the time zone
			requires_time_zone = true;
		}
		has_composites = has_composites || column.Type().id() == LogicalTypeId::STRUCT;
		may_have_float = may_have_float || TypeVisitor::Contains(column.Type(), LogicalTypeId::FLOAT);
		auto read_type = PostgresColumnReadType(table, column);
		auto entry = column_read_types.find(name);
		if (entry == column_read_types.end()) {
			column_read_types[name] = read_type;
		} else if (entry->second != read_type) {
			// columns with this name are read differently in different tables
			entry->second = "?";
		}
		if (index < pg_table.postgres_names.size() && pg_table.postgres_names[index] != name) {
			// DuckDB renames columns whose names only differ in case (e.g. "ID" and "id" -> "ID" and "id:1")
			identifier_spelling[name] = pg_table.postgres_names[index];
			catalog_columns.insert(name);
			continue;
		}
		AddCatalogColumnName(name);
	}
}

string PostgresSQLWriter::WriteColumnName(TableCatalogEntry &table, const ColumnDefinition &column) {
	auto &pg_table = table.Cast<PostgresTableEntry>();
	auto index = column.Logical().index;
	auto &name =
	    index < pg_table.postgres_names.size() ? pg_table.postgres_names[index] : column.Name().GetIdentifierName();
	return PostgresUtils::WriteIdentifier(name);
}

void PostgresSQLWriter::CollectNames(QueryNode &node) {
	if (node.type == QueryNodeType::INSERT_QUERY_NODE) {
		auto table = LookupTable(node.Cast<InsertQueryNode>().qualified_name);
		if (table) {
			AddTableNames(*table);
			table_bindings.insert(table->name.GetIdentifierName());
		}
		table_bindings.insert("excluded");
	}
	if (writes_view) {
		PostgresNameSubqueries(node);
	}
	for (auto &cte : node.cte_map.map) {
		AddQueryName(cte.first);
		table_bindings.insert(cte.first.GetIdentifierName());
		for (auto &alias : cte.second->aliases) {
			AddQueryName(alias);
		}
	}
	ParsedExpressionIterator::EnumerateQueryNodeChildren(
	    node, [&](unique_ptr<ParsedExpression> &child) { CollectNames(*child); },
	    [&](TableRef &ref) { CollectNames(ref); });
}

string PostgresSQLWriter::WriteIdentifier(const string &identifier) {
	// all uses of a name have the spelling of the first one
	AddQueryName(Identifier(identifier));
	auto entry = identifier_spelling.find(identifier);
	return PostgresUtils::WriteIdentifier(entry == identifier_spelling.end() ? identifier : entry->second);
}

string PostgresSQLWriter::WriteIdentifier(const Identifier &identifier) {
	return WriteIdentifier(identifier.GetIdentifierName());
}

optional_ptr<const TableRef>
PostgresSQLWriter::FindSchemaTable(const vector<reference<const unique_ptr<TableRef>>> &tables,
                                   const Identifier &schema, const Identifier &name, idx_t table_scope_count) {
	return PostgresFindTable(tables, name, [&](const TableRef &ref) {
		if (schema.empty()) {
			return true;
		}
		// only a table without an alias has the name of a schema in front
		bool is_table = ref.type == TableReferenceType::BASE_TABLE && ref.alias.empty() &&
		                !IsCTEReference(ref.Cast<BaseTableRef>(), table_scope_count);
		auto table = is_table ? LookupTable(ref.Cast<BaseTableRef>()) : nullptr;
		return table && table->ParentSchema().name == schema;
	});
}

string PostgresSQLWriter::WriteTableName(const Identifier &name, const Identifier &schema) {
	bool is_hidden = false;
	for (idx_t i = table_scopes.size(); i > 0; i--) {
		auto &tables = table_scopes[i - 1];
		auto table = FindSchemaTable(tables, schema, name, i);
		if (!table) {
			is_hidden = is_hidden || PostgresFindTable(tables, name);
			continue;
		}
		bool has_schema =
		    !schema.empty() && std::none_of(tables.begin(), tables.end(), [&](const unique_ptr<TableRef> &ref) {
			    return PostgresIsSemiJoinTable(*ref, *table);
		    });
		if (!has_schema && is_hidden) {
			throw PostgresPushdownNotSupported("two tables with the name " + name.GetIdentifierName());
		}
		return (has_schema ? WriteIdentifier(schema) + "." : "") + WriteIdentifier(PostgresTableName(*table));
	}
	return (schema.empty() ? "" : WriteIdentifier(schema) + ".") + WriteIdentifier(name);
}

string PostgresSQLWriter::WriteCTEName(const Identifier &name) {
	for (idx_t i = cte_scopes.size(); i > 0; i--) {
		auto &scope = cte_scopes[i - 1].get();
		auto entry = scope.map.find(name);
		if (entry != scope.map.end() &&
		    NumericCast<idx_t>(entry - scope.map.begin()) < cte_positions[&scope].visible_ctes) {
			return WriteIdentifier(entry->first);
		}
	}
	return WriteIdentifier(name);
}

const child_list_t<LogicalType> &
PostgresSQLWriter::GetColumns(const vector<reference<const unique_ptr<TableRef>>> &tables, const Identifier &table,
                              idx_t table_scope_count) {
	vector<const TableRef *> refs;
	for (auto &ref : tables) {
		refs.push_back(ref.get().get());
	}
	auto &stars = star_columns[refs];
	auto entry = stars.find(table);
	if (entry == stars.end()) {
		vector<Identifier> names;
		auto types = InferViewQueryTypes(*PostgresCreateProbe(make_uniq<StarExpression>(table), tables, nullptr),
		                                 table_scope_count, names);
		child_list_t<LogicalType> columns;
		for (idx_t i = 0; i < types.size(); i++) {
			columns.emplace_back(names[i], types[i]);
		}
		entry = stars.emplace(table, std::move(columns)).first;
	}
	return entry->second;
}

string PostgresSQLWriter::WriteUsingClause(const JoinRef &join) {
	bool is_natural = join.ref_type == JoinRefType::NATURAL;
	if (join.using_columns.empty() && !is_natural) {
		return string();
	}
	auto names = join.using_columns;
	if (!ambiguous_identifiers.empty()) {
		auto &left_columns = GetColumns({join.left}, Identifier(), table_scopes.size() - 1);
		auto &right_columns = GetColumns({join.right}, Identifier(), table_scopes.size());
		for (auto &left_column : left_columns) {
			auto &left = left_column.first;
			bool is_merged = is_natural;
			for (auto &name : names) {
				if (name == left) {
					name = left;
					is_merged = true;
				}
			}
			for (auto &right_column : right_columns) {
				auto &right = right_column.first;
				if (is_merged && left == right && WriteIdentifier(left) != WriteIdentifier(right)) {
					// Postgres only joins columns with the same letters
					throw PostgresPushdownNotSupported("a join of the columns " + left.GetIdentifierName() + " and " +
					                                   right.GetIdentifierName());
				}
			}
		}
	}
	string result;
	for (auto &name : names) {
		result += (result.empty() ? " USING (" : ", ") + WriteIdentifier(name);
	}
	return result.empty() ? result : result + ")";
}

Identifier PostgresSQLWriter::FindColumnSpelling(const Identifier &table, const Identifier &name) {
	auto base_table = FindColumnTable(table.empty() ? ColumnRefExpression(name) : ColumnRefExpression(name, table));
	if (base_table) {
		return base_table->GetColumn(name).Name();
	}
	for (idx_t i = table_scopes.size(); i > 0; i--) {
		if (table_scopes[i - 1].empty()) {
			continue;
		}
		for (auto &column : GetColumns(table_scopes[i - 1], table, i - 1)) {
			if (column.first == name) {
				return column.first;
			}
		}
		if (!writes_view && PostgresFindTable(table_scopes[i - 1], table)) {
			// Postgres does not look for the column in the outer queries
			throw PostgresPushdownNotSupported("the table " + table.GetIdentifierName() + " without a column " +
			                                   name.GetIdentifierName());
		}
	}
	if (writes_view) {
		throw PostgresPushdownNotSupported("ambiguous column name " + name.GetIdentifierName());
	}
	return name;
}

void PostgresSQLWriter::CollectResultNodes(const QueryNode &node) {
	switch (node.type) {
	case QueryNodeType::SELECT_NODE:
		result_nodes.insert(&node);
		break;
	case QueryNodeType::SET_OPERATION_NODE:
		for (auto &child : node.Cast<SetOperationNode>().children) {
			CollectResultNodes(*child);
		}
		break;
	default:
		break;
	}
}

//! Postgres produces unconstrained NUMERIC values for e.g. sum(BIGINT) or arithmetic on decimals, which are read back
//! as DOUBLE - cast these to the exact NUMERIC type that corresponds to the type DuckDB binds the expression to
static string PostgresExactNumericType(const LogicalType &type) {
	switch (type.id()) {
	case LogicalTypeId::HUGEINT:
		return "NUMERIC(38,0)";
	case LogicalTypeId::UHUGEINT:
		return "NUMERIC(39,0)";
	case LogicalTypeId::DECIMAL:
		return StringUtil::Format("NUMERIC(%d,%d)", DecimalType::GetWidth(type), DecimalType::GetScale(type));
	case LogicalTypeId::LIST: {
		auto child = PostgresExactNumericType(ListType::GetChildType(type));
		return child.empty() ? child : child + "[]";
	}
	default:
		return string();
	}
}

static const LogicalType &PostgresElementType(const LogicalType &type) {
	return type.id() == LogicalTypeId::LIST ? PostgresElementType(ListType::GetChildType(type)) : type;
}

//! The type that a column of a subquery is cast to, a star passes on the columns of its table without a cast
static string PostgresQueryColumnReadType(const LogicalType &type) {
	switch (type.id()) {
	case LogicalTypeId::DOUBLE:
		return "DOUBLE PRECISION";
	case LogicalTypeId::VARCHAR:
		return "TEXT";
	default:
		return string();
	}
}

//! Whether a position of a statement is in a literal or in a name
static bool PostgresIsQuoted(const string &sql, idx_t pos) {
	char quote = '\0';
	for (idx_t i = 0; i < pos; i++) {
		if (quote == '\0' && (sql[i] == '\'' || sql[i] == '"')) {
			quote = sql[i];
		} else if (sql[i] == quote) {
			quote = '\0';
		}
	}
	return quote != '\0';
}

//! The number of calls in an expression that give another value every time
static idx_t PostgresCountRandomCalls(const ParsedExpression &expr) {
	idx_t result = 0;
	if (expr.GetExpressionClass() == ExpressionClass::FUNCTION) {
		auto &name = expr.Cast<FunctionExpression>().FunctionName().GetIdentifierName();
		result = name == "random" || name == "gen_random_uuid" ? 1 : 0;
	} else if (expr.GetExpressionClass() == ExpressionClass::SUBQUERY) {
		auto query = expr.Cast<SubqueryExpression>().Subquery()->node->Copy();
		auto count_calls = [&](unique_ptr<ParsedExpression> &child) {
			result += PostgresCountRandomCalls(*child);
		};
		ParsedExpressionIterator::EnumerateQueryNodeChildren(*query, count_calls);
	}
	ParsedExpressionIterator::EnumerateChildren(
	    expr, [&](const ParsedExpression &child) { result += PostgresCountRandomCalls(child); });
	return result;
}

//! Refuse an expression in which Postgres computes a random value more often than DuckDB
static string PostgresVerifyRandomCalls(const ParsedExpression &expr, string sql) {
	idx_t count = 0;
	for (string call : {"random()", "gen_random_uuid()"}) {
		for (auto pos = sql.find(call); pos != string::npos; pos = sql.find(call, pos + 1)) {
			count += PostgresIsQuoted(sql, pos) ? 0 : 1;
		}
	}
	if (count > 1 && count > PostgresCountRandomCalls(expr)) {
		throw PostgresPushdownNotSupported("a random value that Postgres computes more than once");
	}
	return sql;
}

string PostgresSQLWriter::WriteResultCast(const string &expr, const LogicalType &type) {
	auto exact_type = PostgresExactNumericType(type);
	auto &element_type = PostgresElementType(type);
	// an OID is read as UINTEGER
	if (exact_type.empty() && writes_view && element_type.IsNumeric() && element_type.id() != LogicalTypeId::UINTEGER) {
		exact_type = PostgresUtils::TypeToString(PostgresUtils::ToPostgresType(type));
	}
	return exact_type.empty() ? expr : "CAST(" + expr + " AS " + exact_type + ")";
}

string PostgresSQLWriter::WriteResultCast(const string &expr, idx_t column_index) {
	if (!result_types || column_index >= result_types->size()) {
		return expr;
	}
	return WriteResultCast(expr, (*result_types)[column_index]);
}

//===--------------------------------------------------------------------===//
// Constants / Types
//===--------------------------------------------------------------------===//
string PostgresSQLWriter::WriteConstant(const Value &value) {
	if (writes_view && value.type().id() == LogicalTypeId::UHUGEINT) {
		// Postgres computes exactly beside a signed number, DuckDB in DOUBLE
		throw PostgresPushdownNotSupported("unsupported type " + value.type().ToString());
	}
	if (value.IsNull()) {
		if (value.type().id() == LogicalTypeId::SQLNULL) {
			return "NULL";
		}
		// Postgres resolves untyped NULLs to TEXT in e.g. subqueries - keep the type
		try {
			return "CAST(NULL AS " + WriteType(value.type()) + ")";
		} catch (PostgresPushdownNotSupported &) {
			return "NULL";
		}
	}
	if (value.type().id() == LogicalTypeId::TIMESTAMP_TZ) {
		requires_time_zone = true;
	}
	switch (value.type().id()) {
	case LogicalTypeId::BOOLEAN:
		return BooleanValue::Get(value) ? "TRUE" : "FALSE";
	case LogicalTypeId::TINYINT:
	case LogicalTypeId::SMALLINT:
	case LogicalTypeId::INTEGER:
	case LogicalTypeId::BIGINT:
	case LogicalTypeId::HUGEINT:
	case LogicalTypeId::UTINYINT:
	case LogicalTypeId::USMALLINT:
	case LogicalTypeId::UINTEGER:
	case LogicalTypeId::UBIGINT:
	case LogicalTypeId::UHUGEINT: {
		// literals beyond the BIGINT range are NUMERIC in Postgres
		auto str = value.ToString();
		if (writes_view &&
		    (value.type().id() == LogicalTypeId::HUGEINT || !value.DefaultTryCastAs(LogicalType::BIGINT))) {
			if (!value.DefaultTryCastAs(LogicalType::DECIMAL(Decimal::MAX_WIDTH_DECIMAL, 0))) {
				throw PostgresPushdownNotSupported("the number " + str);
			}
			// a NUMERIC without a width is read as DOUBLE
			return WriteResultCast(str, value.type());
		}
		return StringUtil::StartsWith(str, "-") ? "(" + str + ")" : str;
	}
	case LogicalTypeId::DECIMAL:
		// keep the width and scale - an unconstrained NUMERIC is read back as DOUBLE
		return "CAST(" + PostgresUtils::WriteLiteral(value.ToString()) + " AS " + WriteType(value.type()) + ")";
	case LogicalTypeId::FLOAT:
	case LogicalTypeId::DOUBLE:
		// Postgres reads literals with a decimal point as NUMERIC - write them as typed literals
		// (this also covers inf and nan)
		return "CAST(" + PostgresUtils::WriteLiteral(value.ToString()) + " AS " + WriteType(value.type()) + ")";
	case LogicalTypeId::VARCHAR: {
		// untyped string literals are coerced to the type of the other operand, like DuckDB does
		auto &str = StringValue::Get(value);
		if (str.find('\\') != string::npos) {
			// escape string syntax - independent of the standard_conforming_strings setting
			return "E" + PostgresUtils::WriteLiteral(StringUtil::Replace(str, "\\", "\\\\"));
		}
		return PostgresUtils::WriteLiteral(str);
	}
	case LogicalTypeId::BLOB: {
		static const char *HEX_DIGITS = "0123456789abcdef";
		auto &data = StringValue::Get(value);
		string hex;
		for (auto c : data) {
			auto byte = static_cast<uint8_t>(c);
			hex += HEX_DIGITS[byte >> 4];
			hex += HEX_DIGITS[byte & 0x0F];
		}
		return "decode('" + hex + "', 'hex')";
	}
	case LogicalTypeId::DATE:
		return "DATE " + PostgresUtils::WriteLiteral(value.ToString());
	case LogicalTypeId::TIME:
		return "TIME " + PostgresUtils::WriteLiteral(value.ToString());
	case LogicalTypeId::TIMESTAMP:
		return "TIMESTAMP " + PostgresUtils::WriteLiteral(value.ToString());
	case LogicalTypeId::TIMESTAMP_TZ:
		// without a client context the value is formatted with an explicit UTC offset
		return "TIMESTAMPTZ " + PostgresUtils::WriteLiteral(value.ToString());
	case LogicalTypeId::INTERVAL:
		return "INTERVAL " + PostgresUtils::WriteLiteral(value.ToString());
	case LogicalTypeId::UUID:
		return "UUID " + PostgresUtils::WriteLiteral(value.ToString());
	default:
		throw InternalException("PostgresSQLWriter: unsupported constant type %s - should have been blocked by "
		                        "SupportsPushdown",
		                        value.type().ToString());
	}
}

string PostgresSQLWriter::WriteType(const LogicalType &type) {
	switch (type.id()) {
	case LogicalTypeId::BOOLEAN:
		return "BOOLEAN";
	case LogicalTypeId::SMALLINT:
		return "SMALLINT";
	case LogicalTypeId::INTEGER:
		return "INTEGER";
	case LogicalTypeId::BIGINT:
		return "BIGINT";
	case LogicalTypeId::FLOAT:
		return "REAL";
	case LogicalTypeId::DOUBLE:
		return "DOUBLE PRECISION";
	case LogicalTypeId::DECIMAL:
		return StringUtil::Format("NUMERIC(%d,%d)", DecimalType::GetWidth(type), DecimalType::GetScale(type));
	case LogicalTypeId::VARCHAR:
		return "TEXT";
	case LogicalTypeId::DATE:
		return "DATE";
	case LogicalTypeId::TIME:
		return "TIME";
	case LogicalTypeId::TIMESTAMP:
		return "TIMESTAMP";
	case LogicalTypeId::TIMESTAMP_TZ:
		return "TIMESTAMPTZ";
	case LogicalTypeId::INTERVAL:
		return "INTERVAL";
	case LogicalTypeId::UUID:
		return "UUID";
	case LogicalTypeId::BLOB:
		return "BYTEA";
	default:
		// e.g. user-defined types, which are verified when writing assignments
		throw PostgresPushdownNotSupported("unsupported type " + type.ToString());
	}
}

//===--------------------------------------------------------------------===//
// Type dependent translation
//===--------------------------------------------------------------------===//
static bool PostgresIsIntegerType(const LogicalType &type) {
	switch (type.id()) {
	case LogicalTypeId::TINYINT:
	case LogicalTypeId::SMALLINT:
	case LogicalTypeId::INTEGER:
	case LogicalTypeId::BIGINT:
	case LogicalTypeId::HUGEINT:
	case LogicalTypeId::UTINYINT:
	case LogicalTypeId::USMALLINT:
	case LogicalTypeId::UINTEGER:
	case LogicalTypeId::UBIGINT:
	case LogicalTypeId::UHUGEINT:
		return true;
	default:
		return false;
	}
}

static bool PostgresIsNumericType(const LogicalType &type) {
	return PostgresIsIntegerType(type) || type.id() == LogicalTypeId::DECIMAL || type.id() == LogicalTypeId::FLOAT ||
	       type.id() == LogicalTypeId::DOUBLE;
}

static bool PostgresIsDateTimeType(const LogicalType &type) {
	switch (type.id()) {
	case LogicalTypeId::DATE:
	case LogicalTypeId::TIME:
	case LogicalTypeId::TIMESTAMP:
	case LogicalTypeId::TIMESTAMP_TZ:
		return true;
	default:
		return false;
	}
}

//! DuckDB rounds x * 10^scale half away from zero, a cast of Postgres to NUMERIC starts from 6 or 15 digits of x
static string PostgresFloatToDecimal(const string &expr, const LogicalType &decimal_type) {
	auto width = DecimalType::GetWidth(decimal_type);
	auto scale = DecimalType::GetScale(decimal_type);
	// twice the product as a DOUBLE PRECISION, a half is a whole number then
	auto doubled = "trunc(" + expr + " * CAST('2e" + to_string(scale) + "' AS DOUBLE PRECISION))";
	if (width <= Decimal::MAX_WIDTH_INT64) {
		doubled = "CAST(" + doubled + " AS BIGINT)";
	} else {
		// to_char writes every digit of a DOUBLE PRECISION
		doubled = "CAST(to_char(" + doubled + ", '9." + string(width, '9') + "EEEE') AS NUMERIC)";
	}
	// in halves of the last digit, which the cast to the DECIMAL rounds
	return doubled + " * 0." + string(scale, '0') + "5";
}

//! Whether Postgres formats values of this type as text exactly like DuckDB casts them to VARCHAR - when used as
//! a concat / || argument (the output function is used) or explicitly cast to TEXT (booleans are cast to
//! 'true' / 'false', but output as 't' / 'f')
static bool PostgresHasIdenticalTextFormat(const LogicalType &type, bool explicit_cast = false) {
	switch (type.id()) {
	case LogicalTypeId::BOOLEAN:
		return explicit_cast;
	case LogicalTypeId::SQLNULL:
	case LogicalTypeId::VARCHAR:
	case LogicalTypeId::DECIMAL:
	case LogicalTypeId::UUID:
	case LogicalTypeId::ENUM:
		return true;
	default:
		// doubles (DuckDB writes 3.0, Postgres 3), intervals (2 months vs 2 mons), blobs (escapes vs hex) differ
		// date / time types require the ISO DateStyle, see WriteCast
		return PostgresIsIntegerType(type);
	}
}

string PostgresSQLWriter::WriteCast(const ParsedExpression &child, const LogicalType &target_type) {
	auto source_type = InferType(child);
	if (source_type.id() == LogicalTypeId::INVALID) {
		throw PostgresPushdownNotSupported("cannot determine the source type of a cast");
	}
	return WriteCast(WriteExpression(child), source_type, target_type);
}

string PostgresSQLWriter::WriteCast(const string &child_str, const LogicalType &source_type,
                                    const LogicalType &target_type) {
	if (source_type == target_type) {
		// Postgres can have a narrower number than DuckDB (e.g. a length)
		return writes_view ? WriteResultCast(child_str, target_type) : child_str;
	}
	auto cast = [&](const string &expr) {
		return "CAST(" + expr + " AS " + WriteType(target_type) + ")";
	};
	auto source_id = source_type.id();
	if (source_id == LogicalTypeId::SQLNULL) {
		return cast(child_str);
	}
	switch (target_type.id()) {
	case LogicalTypeId::SMALLINT:
	case LogicalTypeId::INTEGER:
	case LogicalTypeId::BIGINT:
		if (source_id == LogicalTypeId::BOOLEAN) {
			// Postgres only has a BOOLEAN -> INTEGER cast
			return cast("CAST(" + child_str + " AS INTEGER)");
		}
		// note: both DuckDB and Postgres round doubles to the nearest even integer
		if (PostgresIsNumericType(source_type) || source_id == LogicalTypeId::VARCHAR) {
			return cast(child_str);
		}
		break;
	case LogicalTypeId::FLOAT:
	case LogicalTypeId::DOUBLE:
	case LogicalTypeId::DECIMAL:
		if (target_type.id() == LogicalTypeId::DECIMAL &&
		    (source_id == LogicalTypeId::FLOAT || source_id == LogicalTypeId::DOUBLE)) {
			return cast(PostgresFloatToDecimal(child_str, target_type));
		}
		if (PostgresIsNumericType(source_type) || source_id == LogicalTypeId::VARCHAR) {
			return cast(child_str);
		}
		break;
	case LogicalTypeId::BOOLEAN:
		if (PostgresIsIntegerType(source_type)) {
			return "(" + child_str + " <> 0)";
		}
		if (source_id == LogicalTypeId::VARCHAR) {
			return cast(child_str);
		}
		break;
	case LogicalTypeId::VARCHAR:
		if (source_id == LogicalTypeId::DECIMAL) {
			// a NUMERIC has the scale of its value in Postgres
			auto text = cast(WriteResultCast(child_str, source_type));
			bool is_fraction = DecimalType::GetWidth(source_type) == DecimalType::GetScale(source_type);
			// DuckDB writes .5 for a DECIMAL(1,1), Postgres 0.5
			return is_fraction ? "replace(" + text + ", '0.', '.')" : text;
		}
		if (PostgresHasIdenticalTextFormat(source_type, true)) {
			return cast(child_str);
		}
		if (PostgresIsDateTimeType(source_type)) {
			// DuckDB formats dates and times like Postgres' ISO DateStyle
			requires_iso_date_style = true;
			return cast(child_str);
		}
		break;
	case LogicalTypeId::DATE:
	case LogicalTypeId::TIMESTAMP:
	case LogicalTypeId::TIMESTAMP_TZ:
		if (source_id == LogicalTypeId::DATE || source_id == LogicalTypeId::TIMESTAMP ||
		    source_id == LogicalTypeId::TIMESTAMP_TZ || source_id == LogicalTypeId::VARCHAR) {
			return cast(child_str);
		}
		break;
	case LogicalTypeId::TIME:
		if (source_id == LogicalTypeId::TIMESTAMP || source_id == LogicalTypeId::TIMESTAMP_TZ ||
		    source_id == LogicalTypeId::VARCHAR) {
			return cast(child_str);
		}
		break;
	case LogicalTypeId::UUID:
		if (source_id == LogicalTypeId::VARCHAR) {
			return cast(child_str);
		}
		break;
	default:
		break;
	}
	throw PostgresPushdownNotSupported("unsupported cast from " + source_type.ToString() + " to " +
	                                   target_type.ToString());
}

string PostgresSQLWriter::WriteLength(const string &name, const ParsedExpression &child) {
	auto type = InferType(child);
	auto child_str = WriteExpression(child);
	switch (type.id()) {
	case LogicalTypeId::VARCHAR:
		return name + "(" + child_str + ")";
	case LogicalTypeId::LIST:
		if (name == "length" && ListType::GetChildType(type).id() != LogicalTypeId::LIST) {
			// the number of elements of a one-dimensional array
			return "cardinality(" + child_str + ")";
		}
		break;
	default:
		break;
	}
	throw PostgresPushdownNotSupported("unsupported length function argument");
}

//===--------------------------------------------------------------------===//
// Scalar function translation
//===--------------------------------------------------------------------===//
static string PostgresFloat8(const string &expr) {
	return "CAST(" + expr + " AS DOUBLE PRECISION)";
}

//! Normalize a DuckDB date part name, returns an empty string for unsupported parts
static string PostgresNormalizeDatePart(const string &part) {
	static const case_insensitive_map_t<string> DATE_PARTS = {
	    {"year", "year"},
	    {"years", "year"},
	    {"month", "month"},
	    {"months", "month"},
	    {"day", "day"},
	    {"days", "day"},
	    {"hour", "hour"},
	    {"hours", "hour"},
	    {"minute", "minute"},
	    {"minutes", "minute"},
	    {"second", "second"},
	    {"seconds", "second"},
	    {"millisecond", "millisecond"},
	    {"milliseconds", "millisecond"},
	    {"microsecond", "microsecond"},
	    {"microseconds", "microsecond"},
	    {"quarter", "quarter"},
	    {"quarters", "quarter"},
	    {"week", "week"},
	    {"weeks", "week"},
	    {"weekofyear", "week"},
	    {"dow", "dow"},
	    {"dayofweek", "dow"},
	    {"isodow", "isodow"},
	    {"doy", "doy"},
	    {"dayofyear", "doy"},
	    {"isoyear", "isoyear"},
	    {"decade", "decade"},
	    {"decades", "decade"},
	    {"century", "century"},
	    {"centuries", "century"},
	    {"millennium", "millennium"},
	    {"millennia", "millennium"},
	    {"millenniums", "millennium"},
	    {"epoch", "epoch"},
	    {"julian", "julian"},
	};
	auto entry = DATE_PARTS.find(part);
	return entry == DATE_PARTS.end() ? string() : entry->second;
}

static bool PostgresIsTimestampType(const LogicalType &type) {
	return type.id() == LogicalTypeId::DATE || type.id() == LogicalTypeId::TIMESTAMP ||
	       type.id() == LogicalTypeId::TIMESTAMP_TZ;
}

string PostgresSQLWriter::WriteDatePart(const string &part, const ParsedExpression &arg) {
	auto type = InferType(arg);
	auto arg_str = WriteExpression(arg);
	bool supported;
	switch (type.id()) {
	case LogicalTypeId::DATE:
	case LogicalTypeId::TIMESTAMP:
	case LogicalTypeId::TIMESTAMP_TZ:
		supported = true;
		break;
	case LogicalTypeId::TIME:
		supported = part == "hour" || part == "minute" || part == "second" || part == "millisecond" ||
		            part == "microsecond" || part == "epoch";
		break;
	case LogicalTypeId::INTERVAL:
		supported = part == "year" || part == "month" || part == "day" || part == "hour" || part == "minute" ||
		            part == "second" || part == "millisecond" || part == "microsecond" || part == "epoch";
		break;
	default:
		supported = false;
		break;
	}
	if (!supported) {
		throw PostgresPushdownNotSupported("unsupported date part");
	}
	if (part == "epoch" || part == "julian") {
		// DuckDB returns a DOUBLE
		return PostgresFloat8("EXTRACT(" + StringUtil::Upper(part) + " FROM " + arg_str + ")");
	}
	string field = part;
	if (part == "millisecond" || part == "microsecond") {
		field += "s";
	}
	string extract = "EXTRACT(" + StringUtil::Upper(field) + " FROM " + arg_str + ")";
	if (part == "second" || part == "millisecond") {
		// Postgres includes the fractional part
		extract = "trunc(" + extract + ")";
	}
	if (part == "year" && type.id() != LogicalTypeId::INTERVAL) {
		// DuckDB uses astronomical year numbering (0 is 1 BC), Postgres uses negative years for BC years
		extract = "(CASE WHEN " + extract + " < 0 THEN " + extract + " + 1 ELSE " + extract + " END)";
	}
	// DuckDB's date parts are BIGINTs, EXTRACT returns NUMERIC
	return "CAST(" + extract + " AS BIGINT)";
}

string PostgresSQLWriter::WriteDateDiff(const string &part, const ParsedExpression &start,
                                        const ParsedExpression &end) {
	auto start_type = InferType(start);
	auto end_type = InferType(end);
	auto is_supported = [](const LogicalType &type) {
		return type.id() == LogicalTypeId::DATE || type.id() == LogicalTypeId::TIMESTAMP;
	};
	if (!is_supported(start_type) || !is_supported(end_type)) {
		// note: DuckDB computes differences of TIMESTAMP WITH TIME ZONE values with calendar arithmetic
		throw PostgresPushdownNotSupported("unsupported date_diff argument");
	}
	auto start_str = WriteExpression(start);
	auto end_str = WriteExpression(end);
	auto extract = [](const string &field, const string &expr) {
		return "CAST(EXTRACT(" + field + " FROM " + expr + ") AS BIGINT)";
	};
	auto diff = [&](const string &field) {
		return "(" + extract(field, end_str) + " - " + extract(field, start_str) + ")";
	};
	auto months = [&](const string &expr) {
		return "(" + extract("YEAR", expr) + " * 12 + " + extract("MONTH", expr) + " - 1)";
	};
	// DuckDB counts the boundaries crossed - for units of time with a floor division of the epoch
	auto epoch_units = [&](const string &units) {
		return "CAST(floor(EXTRACT(EPOCH FROM " + end_str + ") * " + units + ") - floor(EXTRACT(EPOCH FROM " +
		       start_str + ") * " + units + ") AS BIGINT)";
	};
	auto days = "(CAST(" + end_str + " AS DATE) - CAST(" + start_str + " AS DATE))";
	if (part == "year" || part == "isoyear") {
		return diff(StringUtil::Upper(part));
	}
	if (part == "decade" || part == "century" || part == "millennium") {
		auto divisor = part == "decade" ? "10" : part == "century" ? "100" : "1000";
		return "(" + extract("YEAR", end_str) + " / " + divisor + " - " + extract("YEAR", start_str) + " / " + divisor +
		       ")";
	}
	if (part == "month") {
		return "(" + months(end_str) + " - " + months(start_str) + ")";
	}
	if (part == "quarter") {
		return "(" + months(end_str) + " / 3 - " + months(start_str) + " / 3)";
	}
	if (part == "day") {
		return "CAST(" + days + " AS BIGINT)";
	}
	if (part == "week") {
		// weeks count the distance in days, not the Monday crossings
		return "CAST(" + days + " / 7 AS BIGINT)";
	}
	if (part == "hour") {
		return epoch_units("1 / 3600.0");
	}
	if (part == "minute") {
		return epoch_units("1 / 60.0");
	}
	if (part == "second") {
		return epoch_units("1");
	}
	if (part == "millisecond") {
		return epoch_units("1000");
	}
	if (part == "microsecond") {
		return epoch_units("1000000");
	}
	throw PostgresPushdownNotSupported("unsupported date_diff part");
}

static const char *PostgresDateTruncParts[] = {"microseconds", "milliseconds", "second",     "minute",  "hour",
                                               "day",          "week",         "month",      "quarter", "year",
                                               "decade",       "century",      "millennium", nullptr};

string PostgresSQLWriter::WriteRound(const vector<FunctionArgument> &children, bool half_even) {
	auto &arg = children[0].GetExpression();
	auto type = InferType(arg);
	int64_t precision = 0;
	if (children.size() == 2) {
		Value value;
		if (!PostgresCapabilities::TryGetConstantValue(children[1].GetExpression(), value)) {
			throw InternalException("PostgresSQLWriter: round precision must be a constant");
		}
		precision = BigIntValue::Get(value.DefaultCastAs(LogicalType::BIGINT));
	}
	auto arg_str = WriteExpression(arg);
	if (PostgresIsIntegerType(type)) {
		if (precision >= 0) {
			return arg_str;
		}
		if (half_even) {
			throw PostgresPushdownNotSupported("unsupported round_even argument");
		}
		// NUMERIC rounding rounds half away from zero, like DuckDB - the result keeps the integer type
		return "CAST(round(" + arg_str + ", " + to_string(precision) + ") AS " + WriteType(type) + ")";
	}
	if (type.id() == LogicalTypeId::DECIMAL && !half_even) {
		return "round(" + arg_str + ", " + to_string(precision) + ")";
	}
	if (type.id() != LogicalTypeId::DOUBLE || precision > 22 || precision < -22) {
		throw PostgresPushdownNotSupported("unsupported round argument");
	}
	// the argument is written up to six times, this bounds the text of nested calls
	static constexpr idx_t MAX_ARGUMENT_LENGTH = 100000;
	if (arg_str.size() > MAX_ARGUMENT_LENGTH) {
		throw PostgresPushdownNotSupported("the text of a round argument is too long");
	}
	string modifier = "CAST('1e" + to_string(precision < 0 ? -precision : precision) + "' AS DOUBLE PRECISION)";
	string scaled = precision == 0 ? arg_str : "(" + arg_str + (precision > 0 ? " * " : " / ") + modifier + ")";
	if (precision > 0) {
		// the product can be rounded to a half that the value is not on, DuckDB rounds the exact value then,
		// 41 digits are enough to tell the value from the half
		auto digits = "CAST(to_char(abs(" + PostgresFloat8(arg_str) + "), '9." + string(40, '9') + "EEEE') AS NUMERIC)";
		auto condition = "abs(" + scaled + " - trunc(" + scaled + ")) = 0.5";
		if (half_even) {
			// round(DOUBLE PRECISION) takes a value that is on the half to the even number
			condition =
			    "CASE WHEN " + condition + " THEN " + digits + " * 1e" + to_string(precision) + " % 1 <> 0.5 END";
		}
		return "(CASE WHEN " + condition + " THEN sign(" + arg_str + ") * CAST(round(" + digits + ", " +
		       to_string(precision) + ") AS DOUBLE PRECISION) ELSE round(" + scaled + ") / " + modifier + " END)";
	}
	// Postgres' round(DOUBLE PRECISION) rounds half to even like DuckDB's round_even, half away from zero is written
	// with the exact fractional part
	string rounded;
	if (half_even) {
		rounded = "round(" + scaled + ")";
	} else {
		rounded = "(CASE WHEN abs(" + scaled + " - trunc(" + scaled + ")) >= 0.5 THEN trunc(" + scaled + ") + sign(" +
		          scaled + ") ELSE trunc(" + scaled + ") END)";
	}
	return precision == 0 ? rounded : "(" + rounded + " * " + modifier + ")";
}

//! DuckDB's division of numbers is a DOUBLE division (Postgres performs integer division on integers) - and
//! dividing by zero yields inf / NaN where Postgres raises an error
bool PostgresSQLWriter::HasDefaultDivisionSemantics() {
	Value ieee_floating_point_ops;
	if (context.TryGetCurrentSetting("ieee_floating_point_ops", ieee_floating_point_ops) &&
	    !ieee_floating_point_ops.IsNull() && !BooleanValue::Get(ieee_floating_point_ops)) {
		return false;
	}
	Value error_on_division_by_zero;
	if (context.TryGetCurrentSetting("error_on_division_by_zero", error_on_division_by_zero) &&
	    !error_on_division_by_zero.IsNull() && !BooleanValue::Get(error_on_division_by_zero)) {
		return false;
	}
	return true;
}

string PostgresSQLWriter::WriteDivision(const ParsedExpression &left, const ParsedExpression &right) {
	if (!HasDefaultDivisionSemantics()) {
		throw PostgresPushdownNotSupported("non-default division semantics");
	}
	bool is_float = IsFloatOperation({left, right});
	auto x = PostgresFloat8(is_float ? WriteCommonValue(left, LogicalType::FLOAT) : WriteExpression(left));
	auto y = is_float ? WriteCommonValue(right, LogicalType::FLOAT) : WriteExpression(right);
	Value value;
	if (PostgresCapabilities::TryGetConstantValue(right, value)) {
		auto double_value = value.DefaultTryCastAs(LogicalType::DOUBLE);
		if (double_value && !double_value->IsNull() && DoubleValue::Get(*double_value) != 0) {
			// division by a non-zero constant
			return "(" + x + " / " + y + ")";
		}
	}
	y = PostgresFloat8(y);
	// note: Postgres considers NaN equal to itself and larger than any other value
	return "(CASE WHEN " + y + " = 0 THEN (CASE WHEN " + x + " = 'NaN' OR " + x +
	       " = 0 THEN CAST('NaN' AS DOUBLE PRECISION) WHEN " + x +
	       " > 0 THEN CAST('Infinity' AS DOUBLE PRECISION) WHEN " + x +
	       " < 0 THEN CAST('-Infinity' AS DOUBLE PRECISION) END) ELSE " + x + " / " + y + " END)";
}

bool PostgresSQLWriter::TryWriteSpecialFunction(const string &name, const vector<FunctionArgument> &children,
                                                string &result) {
	auto arg = [&](idx_t i) -> const ParsedExpression & {
		return children[i].GetExpression();
	};
	auto require_types = [&](std::function<bool(const LogicalType &)> check) {
		for (auto &child : children) {
			if (!check(InferType(child.GetExpression()))) {
				throw PostgresPushdownNotSupported("unsupported argument type for " + name);
			}
		}
	};
	auto is_string = [](const LogicalType &type) {
		return type.id() == LogicalTypeId::VARCHAR || type.id() == LogicalTypeId::SQLNULL;
	};
	auto is_number = [](const LogicalType &type) {
		return PostgresIsNumericType(type) || type.id() == LogicalTypeId::SQLNULL;
	};
	auto is_integer = [](const LogicalType &type) {
		return PostgresIsIntegerType(type) || type.id() == LogicalTypeId::SQLNULL;
	};
	auto literal_string = [&](idx_t i) {
		Value value;
		if (!PostgresCapabilities::TryGetConstantValue(arg(i), value) || value.IsNull()) {
			throw InternalException("PostgresSQLWriter: expected a string literal");
		}
		return StringValue::Get(value.DefaultCastAs(LogicalType::VARCHAR));
	};
	if (name == "lower" || name == "lcase") {
		require_types(is_string);
		result = "lower(" + WriteExpression(arg(0)) + ")";
		return true;
	}
	if (name == "~~*" || name == "!~~*") {
		require_types(is_string);
		result = "(" + WriteExpression(arg(0)) + (name == "~~*" ? " ILIKE " : " NOT ILIKE ") + WriteExpression(arg(1)) +
		         " ESCAPE '')";
		return true;
	}
	if (name == "nullif" && (!grouping_keys.empty() || InferType(arg(0)) != InferType(arg(1)))) {
		// Postgres returns the first argument with the type that both are compared as and has no grouping key in it
		auto case_expr = make_uniq<CaseExpression>();
		CaseCheck check;
		check.when_expr = make_uniq<ComparisonExpression>(ExpressionType::COMPARE_EQUAL, arg(0).Copy(), arg(1).Copy());
		check.then_expr = ConstantExpression::Null();
		case_expr->CaseChecksMutable().push_back(std::move(check));
		case_expr->ElseMutable() = arg(0).Copy();
		written_expressions.push_back(std::move(case_expr));
		result = WriteExpression(*written_expressions.back());
		return true;
	}
	if (name == "contains") {
		// DuckDB's contains also checks list / map membership
		require_types(is_string);
		result = "(strpos(" + WriteExpression(arg(0)) + ", " + WriteExpression(arg(1)) + ") > 0)";
		return true;
	}
	if (name == "ends_with" || name == "suffix") {
		require_types(is_string);
		auto str = WriteExpression(arg(0));
		auto suffix = WriteExpression(arg(1));
		result = "(right(" + str + ", length(" + suffix + ")) = " + suffix + ")";
		return true;
	}
	if (name == "^@") {
		require_types(is_string);
		result = WriteFunctionCall("starts_with", children, false, string());
		return true;
	}
	if (name == "translate") {
		require_types(is_string);
		result = name + "(" + WriteArgumentList(children) + ")";
		return true;
	}
	if (name == "unicode") {
		require_types(is_string);
		// DuckDB returns -1 for an empty string, Postgres' ascii returns 0
		auto x = WriteExpression(arg(0));
		result = "(CASE WHEN " + x + " = '' THEN -1 ELSE ascii(" + x + ") END)";
		return true;
	}
	if (name == "trunc" && children.size() == 1) {
		auto type = InferType(arg(0));
		if (PostgresIsIntegerType(type)) {
			// DuckDB returns the integer itself - Postgres would compute in DOUBLE PRECISION
			result = WriteExpression(arg(0));
			return true;
		}
		return false;
	}
	if (name == "chr") {
		require_types(is_integer);
		result = "chr(CAST(" + WriteExpression(arg(0)) + " AS INTEGER))";
		return true;
	}
	if (name == "sha256") {
		auto type = InferType(arg(0));
		auto arg_str = WriteExpression(arg(0));
		if (type.id() == LogicalTypeId::VARCHAR) {
			arg_str = "convert_to(" + arg_str + ", 'UTF8')";
		} else if (type.id() != LogicalTypeId::BLOB) {
			throw PostgresPushdownNotSupported("unsupported sha256 argument");
		}
		result = "encode(sha256(" + arg_str + "), 'hex')";
		return true;
	}
	if (name == "sqrt") {
		require_types(is_number);
		// Postgres raises an error where DuckDB yields NaN
		auto x = PostgresFloat8(WriteExpression(arg(0)));
		result = "(CASE WHEN " + x + " < 0 THEN CAST('NaN' AS DOUBLE PRECISION) ELSE sqrt(" + x + ") END)";
		return true;
	}
	if (name == "ln" || ((name == "log" || name == "log10") && children.size() == 1)) {
		require_types(is_number);
		// Postgres raises an error where DuckDB yields -inf / NaN
		auto x = PostgresFloat8(WriteExpression(arg(0)));
		result = "(CASE WHEN " + x + " = 0 THEN CAST('-Infinity' AS DOUBLE PRECISION) WHEN " + x +
		         " < 0 THEN CAST('NaN' AS DOUBLE PRECISION) ELSE " + (name == "ln" ? "ln(" : "log(") + x + ") END)";
		return true;
	}
	if (name == "log") {
		// the two argument variant is only available for NUMERIC in Postgres
		throw PostgresPushdownNotSupported("unsupported log");
	}
	if (name == "exp") {
		require_types(is_number);
		// Postgres raises an error on underflow / overflow where DuckDB yields 0 / inf
		auto x = PostgresFloat8(WriteExpression(arg(0)));
		result = "(CASE WHEN " + x + " < -745.2 THEN CAST(0 AS DOUBLE PRECISION) WHEN " + x + " > 709.79 AND " + x +
		         " <> 'NaN' THEN CAST('Infinity' AS DOUBLE PRECISION) ELSE exp(" + x + ") END)";
		return true;
	}
	if (name == "pow" || name == "power" || name == "^" || name == "**") {
		require_types(is_number);
		auto x = PostgresFloat8(WriteExpression(arg(0)));
		auto y = PostgresFloat8(WriteExpression(arg(1)));
		// Postgres raises an error where DuckDB yields inf / NaN
		// (C's pow(-inf, y) is inf for a positive and 0 for a negative non-integer y)
		auto fractional = y + " <> trunc(" + y + ")";
		result = "(CASE WHEN " + x + " = 0 AND " + y + " < 0 THEN CAST('Infinity' AS DOUBLE PRECISION) WHEN " + x +
		         " = '-Infinity' AND " + fractional + " THEN (CASE WHEN " + y +
		         " > 0 THEN CAST('Infinity' AS DOUBLE PRECISION) ELSE CAST(0 AS DOUBLE PRECISION) END) WHEN " + x +
		         " < 0 AND " + fractional + " THEN CAST('NaN' AS DOUBLE PRECISION) ELSE power(" + x + ", " + y +
		         ") END)";
		return true;
	}
	if (name == "isnan" || name == "isinf" || name == "isfinite") {
		auto type = InferType(arg(0));
		auto x = WriteExpression(arg(0));
		if (type.id() == LogicalTypeId::FLOAT || type.id() == LogicalTypeId::DOUBLE) {
			// Postgres considers NaN equal to itself
			auto is_nan = "(" + x + " = 'NaN')";
			auto is_inf = "(abs(" + x + ") = 'Infinity')";
			if (name == "isnan") {
				result = is_nan;
			} else if (name == "isinf") {
				result = is_inf;
			} else {
				result = "(NOT (" + is_nan + " OR " + is_inf + "))";
			}
			return true;
		}
		if (PostgresIsTimestampType(type) && name != "isnan") {
			result = name == "isfinite" ? "isfinite(" + x + ")" : "(NOT isfinite(" + x + "))";
			return true;
		}
		throw PostgresPushdownNotSupported("unsupported argument for " + name);
	}
	if (name == "gcd" || name == "lcm" || name == "greatest_common_divisor" || name == "least_common_multiple") {
		require_types(is_integer);
		result = string(name == "gcd" || name == "greatest_common_divisor" ? "gcd(" : "lcm(") +
		         WriteArgumentList(children) + ")";
		return true;
	}
	if (name == "xor" || name == "&" || name == "|" || name == "~") {
		require_types(is_integer);
		if (children.size() == 1) {
			result = "(~" + WriteExpression(arg(0)) + ")";
		} else {
			auto op = name == "xor" ? string("#") : name;
			result = "(" + WriteExpression(arg(0)) + " " + op + " " + WriteExpression(arg(1)) + ")";
		}
		return true;
	}
	if (name == "round" || name == "round_even" || name == "roundbankers") {
		result = WriteRound(children, name != "round");
		return true;
	}
	if (name == "date_part" || name == "datepart") {
		auto part = PostgresNormalizeDatePart(literal_string(0));
		if (part.empty()) {
			throw PostgresPushdownNotSupported("unsupported date part");
		}
		result = WriteDatePart(part, arg(1));
		return true;
	}
	static const case_insensitive_map_t<string> PART_FUNCTIONS = {{"year", "year"},
	                                                              {"month", "month"},
	                                                              {"day", "day"},
	                                                              {"dayofmonth", "day"},
	                                                              {"hour", "hour"},
	                                                              {"minute", "minute"},
	                                                              {"second", "second"},
	                                                              {"millisecond", "millisecond"},
	                                                              {"microsecond", "microsecond"},
	                                                              {"quarter", "quarter"},
	                                                              {"dayofweek", "dow"},
	                                                              {"isodow", "isodow"},
	                                                              {"dayofyear", "doy"},
	                                                              {"week", "week"},
	                                                              {"weekofyear", "week"},
	                                                              {"isoyear", "isoyear"},
	                                                              {"decade", "decade"},
	                                                              {"century", "century"},
	                                                              {"millennium", "millennium"},
	                                                              {"epoch", "epoch"}};
	auto part_entry = PART_FUNCTIONS.find(name);
	if (part_entry != PART_FUNCTIONS.end()) {
		result = WriteDatePart(part_entry->second, arg(0));
		return true;
	}
	if (name == "epoch_ms") {
		auto type = InferType(arg(0));
		if (!PostgresIsTimestampType(type)) {
			// epoch_ms(BIGINT) converts milliseconds to a timestamp
			throw PostgresPushdownNotSupported("unsupported epoch_ms argument");
		}
		result = "CAST(round(EXTRACT(EPOCH FROM " + WriteExpression(arg(0)) + ") * 1000) AS BIGINT)";
		return true;
	}
	if (name == "date_diff" || name == "datediff") {
		auto part = PostgresNormalizeDatePart(literal_string(0));
		result = WriteDateDiff(part, arg(1), arg(2));
		return true;
	}
	if (name == "date_trunc" || name == "datetrunc") {
		auto part = PostgresNormalizeDatePart(literal_string(0));
		if (part == "millisecond" || part == "microsecond") {
			part += "s";
		}
		bool supported_part = false;
		for (idx_t i = 0; PostgresDateTruncParts[i]; i++) {
			if (part == PostgresDateTruncParts[i]) {
				supported_part = true;
			}
		}
		auto type = InferType(arg(1));
		auto x = WriteExpression(arg(1));
		if (!supported_part || !PostgresIsTimestampType(type)) {
			throw PostgresPushdownNotSupported("unsupported date_trunc");
		}
		if (type.id() == LogicalTypeId::DATE) {
			// DuckDB truncates dates to a TIMESTAMP - Postgres would pick the TIMESTAMP WITH TIME ZONE overload
			x = "CAST(" + x + " AS TIMESTAMP)";
		}
		result = "date_trunc('" + part + "', " + x + ")";
		return true;
	}
	if (name == "last_day") {
		auto type = InferType(arg(0));
		if (type.id() != LogicalTypeId::DATE && type.id() != LogicalTypeId::TIMESTAMP) {
			throw PostgresPushdownNotSupported("unsupported last_day argument");
		}
		result = "CAST(date_trunc('month', CAST(" + WriteExpression(arg(0)) +
		         " AS TIMESTAMP)) + INTERVAL '1 month' - INTERVAL '1 day' AS DATE)";
		return true;
	}
	if (name == "make_date") {
		require_types(is_integer);
		if (children.size() != 3) {
			throw PostgresPushdownNotSupported("unsupported make_date");
		}
		// DuckDB uses astronomical year numbering (0 is 1 BC), Postgres uses negative years for BC years (-1 is 1 BC)
		auto year = "CAST(" + WriteExpression(arg(0)) + " AS INTEGER)";
		result = "make_date((CASE WHEN " + year + " <= 0 THEN " + year + " - 1 ELSE " + year + " END), CAST(" +
		         WriteExpression(arg(1)) + " AS INTEGER), CAST(" + WriteExpression(arg(2)) + " AS INTEGER))";
		return true;
	}
	if (name == "to_timestamp") {
		require_types(is_number);
		result = "to_timestamp(" + PostgresFloat8(WriteExpression(arg(0))) + ")";
		return true;
	}
	return false;
}

//===--------------------------------------------------------------------===//
// Expressions
//===--------------------------------------------------------------------===//
string PostgresSQLWriter::WriteExpressionList(const vector<unique_ptr<ParsedExpression>> &expressions,
                                              const string &separator) {
	string result;
	for (auto &expr : expressions) {
		if (!result.empty()) {
			result += separator;
		}
		result += WriteExpression(*expr);
	}
	return result;
}

string PostgresSQLWriter::WriteColumnRef(const ColumnRefExpression &column_ref) {
	auto &names = column_ref.ColumnNames();
	if (names.size() == 1 && catalog_columns.count(names[0].GetIdentifierName()) == 0) {
		// SQL value functions without parentheses are parsed as column references - they are evaluated by Postgres
		// (at the start of the Postgres transaction, in the DuckDB time zone)
		static const case_insensitive_map_t<string> VALUE_FUNCTIONS = {{"current_date", "CURRENT_DATE"},
		                                                               {"current_timestamp", "CURRENT_TIMESTAMP"},
		                                                               {"localtimestamp", "LOCALTIMESTAMP"}};
		auto entry = VALUE_FUNCTIONS.find(names[0].GetIdentifierName());
		if (entry != VALUE_FUNCTIONS.end()) {
			requires_time_zone = true;
			return entry->second;
		}
	}
	if (names.size() == 2) {
		auto entry = table_function_aliases.find(names[0].GetIdentifierName());
		if (entry != table_function_aliases.end() &&
		    StringUtil::CIEquals(entry->second, names[1].GetIdentifierName())) {
			auto table = WriteTableName(names[0]);
			return table + "." + table;
		}
	}
	if (names.size() == 1 && catalog_columns.count(names[0].GetIdentifierName()) == 0) {
		for (auto &entry : table_function_aliases) {
			if (StringUtil::CIEquals(entry.second, names[0].GetIdentifierName())) {
				return WriteTableName(Identifier(entry.first));
			}
		}
	}
	if (names.size() == 1 && on_conflict_target && query_depth == on_conflict_depth &&
	    on_conflict_target->ColumnExists(names[0])) {
		// unqualified columns in ON CONFLICT DO UPDATE refer to the existing row in DuckDB - in Postgres they could
		// also refer to the excluded row
		auto &column = on_conflict_target->GetColumn(names[0]);
		auto result = on_conflict_binding + "." + WriteColumnName(*on_conflict_target, column);
		auto read_type = PostgresColumnReadType(*on_conflict_target, column);
		return read_type.empty() ? result : "CAST(" + result + " AS " + read_type + ")";
	}
	if (column_ref.IsQualified() && ExpressionBinder::IsPotentialAlias(column_ref) &&
	    table_bindings.count(names[0].GetIdentifierName()) == 0) {
		// Postgres has no prefix for the names of results
		throw PostgresPushdownNotSupported("the prefix alias in an expression");
	}
	// figure out how many leading names qualify the column (schema.table.column / table.column) - any
	// remaining names are struct (composite type) field accesses
	idx_t column_index = 0;
	if (names.size() >= 2 && table_bindings.count(names[0].GetIdentifierName()) > 0) {
		column_index = 1;
	} else if (names.size() >= 3 && table_bindings.count(names[1].GetIdentifierName()) > 0) {
		column_index = 2;
	}
	optional_ptr<TableCatalogEntry> binding_table;
	bool is_other_table = false;
	if (column_index == 1 && names.size() >= 3) {
		// a schema can have the name of its table
		auto table = FindBindingTable(names[0], names[1]);
		if (table && table->ColumnExists(names[2])) {
			column_index = 2;
		}
	}
	if (column_index > 0) {
		binding_table = FindBindingTable(column_index > 1 ? names[0] : Identifier(), names[column_index - 1]);
		if (binding_table && !binding_table->ColumnExists(names[column_index])) {
			bool is_virtual = false;
			for (auto &column : binding_table->GetVirtualColumns()) {
				is_virtual = is_virtual || column.second.name == names[column_index];
			}
			binding_table = nullptr;
			is_other_table = !writes_view && !is_virtual;
		} else if (!binding_table && !writes_view) {
			// a subquery can hide a table of another query
			idx_t table_count = 0;
			for (auto &tables : table_scopes) {
				table_count += PostgresFindTable(tables, names[column_index - 1]) ? 1 : 0;
			}
			is_other_table = table_count > 1;
		}
	} else if (writes_view) {
		binding_table = FindColumnTable(ColumnRefExpression(names[0]));
	}
	bool is_ambiguous = ambiguous_identifiers.count(names[column_index].GetIdentifierName()) > 0;
	if (column_index == 0 && is_ambiguous && !writes_view) {
		// the column has different spellings in different tables - which one is referenced is not known
		throw PostgresPushdownNotSupported("ambiguous column name " + names[column_index].GetIdentifierName());
	}
	if (column_index == 0) {
		VerifyLeftColumn(names[0]);
		VerifyRow(names[0]);
	}
	auto spelling = names[column_index];
	if (!binding_table && (is_ambiguous || is_other_table)) {
		// the tables and subqueries can have columns with each of the spellings
		spelling = FindColumnSpelling(column_index > 0 ? names[column_index - 1] : Identifier(), spelling);
	}
	string result;
	if (column_index > 0) {
		result = WriteTableName(names[column_index - 1], column_index > 1 ? names[0] : Identifier()) + ".";
	}
	if (binding_table) {
		result += WriteColumnName(*binding_table, binding_table->GetColumn(names[column_index]));
	} else {
		result += WriteIdentifier(spelling);
	}
	if (column_index + 1 == names.size()) {
		string read_type;
		auto &column_name = names[column_index];
		// a star of a subquery can pass on a column as Postgres has it
		bool is_query_column = column_index > 0 && !binding_table && !writes_view && !table_scopes.empty();
		if (binding_table) {
			read_type = PostgresColumnReadType(*binding_table, binding_table->GetColumn(column_name));
		} else if (column_index == 0 || is_query_column) {
			auto entry = column_read_types.find(column_name.GetIdentifierName());
			if (entry != column_read_types.end()) {
				read_type = entry->second;
			}
		}
		if (read_type == "?" && !writes_view && !is_query_column) {
			throw PostgresPushdownNotSupported("ambiguous column reference " + column_name.GetIdentifierName());
		}
		if (!read_type.empty() && (writes_view || is_query_column)) {
			// a column of a subquery or CTE can have the name of a table column
			InferViewType(column_ref);
			auto type = InferType(column_ref);
			if (type.id() == LogicalTypeId::INVALID) {
				throw PostgresPushdownNotSupported("ambiguous column reference " + column_name.GetIdentifierName());
			}
			read_type = PostgresQueryColumnReadType(type);
		}
		if (!read_type.empty()) {
			result = "CAST(" + result + " AS " + read_type + ")";
		}
	} else {
		vector<Identifier> column(names.begin(), names.begin() + NumericCast<int64_t>(column_index + 1));
		written_expressions.push_back(make_uniq<ColumnRefExpression>(std::move(column)));
		result = WriteFields(result, *written_expressions.back(), names, column_index + 1);
	}
	return result;
}

string PostgresSQLWriter::WriteFields(string result, const ParsedExpression &expr, const vector<Identifier> &names,
                                      idx_t index) {
	InferViewType(expr);
	auto entry = type_cache.find(&expr);
	auto type = entry == type_cache.end() ? InferTypeInternal(expr) : entry->second;
	for (; index < names.size(); index++) {
		LogicalType field_type = LogicalType::INVALID;
		if (type.id() == LogicalTypeId::STRUCT) {
			for (auto &field : StructType::GetChildTypes(type)) {
				if (field.first == names[index]) {
					// Postgres requires parentheses for field accesses
					result = "(" + result + ")." + PostgresUtils::WriteIdentifier(field.first.GetIdentifierName());
					field_type = field.second;
					break;
				}
			}
		}
		if (field_type.id() == LogicalTypeId::INVALID) {
			throw PostgresPushdownNotSupported("cannot determine the type of the field " +
			                                   names[index].GetIdentifierName());
		}
		type = field_type;
	}
	// DuckDB reads some types of Postgres as DOUBLE or VARCHAR, in a field as in a column
	auto read_type = PostgresQueryColumnReadType(type);
	return read_type.empty() ? result : "CAST(" + result + " AS " + read_type + ")";
}

string PostgresSQLWriter::WriteArgumentList(const vector<FunctionArgument> &arguments) {
	string result;
	for (auto &argument : arguments) {
		if (!result.empty()) {
			result += ", ";
		}
		result += WriteExpression(argument.GetExpression());
	}
	return result;
}

static bool PostgresIsAggregateName(const string &name) {
	static const case_insensitive_set_t REWRITTEN_AGGREGATES = {"count_if",      "countif",       "median",  "quantile",
	                                                            "quantile_cont", "quantile_disc", "arg_min", "arg_max",
	                                                            "min_by",        "max_by"};
	return REWRITTEN_AGGREGATES.count(name) > 0;
}

//! Whether Postgres arrays of this type are read back as the corresponding DuckDB list
static bool PostgresSupportsArrayElement(const LogicalType &type) {
	switch (type.id()) {
	case LogicalTypeId::BOOLEAN:
	case LogicalTypeId::SMALLINT:
	case LogicalTypeId::INTEGER:
	case LogicalTypeId::BIGINT:
	case LogicalTypeId::FLOAT:
	case LogicalTypeId::DOUBLE:
	case LogicalTypeId::DECIMAL:
	case LogicalTypeId::VARCHAR:
	case LogicalTypeId::DATE:
	case LogicalTypeId::TIME:
	case LogicalTypeId::TIMESTAMP:
	case LogicalTypeId::TIMESTAMP_TZ:
	case LogicalTypeId::UUID:
		return true;
	default:
		return false;
	}
}

//! How values of a type are ordered with respect to strings
enum class PostgresStringOrdering : uint8_t {
	//! no strings are compared
	NONE,
	//! strings (or lists of strings) - the collation can be pinned
	COLLATABLE,
	//! strings nested in other types (or an unknown type) - the collation cannot be pinned
	NOT_COLLATABLE
};

static PostgresStringOrdering PostgresGetStringOrdering(const LogicalType &type) {
	switch (type.id()) {
	case LogicalTypeId::VARCHAR:
		return PostgresStringOrdering::COLLATABLE;
	case LogicalTypeId::LIST:
		// arrays of text are collatable
		return PostgresGetStringOrdering(ListType::GetChildType(type));
	case LogicalTypeId::ARRAY:
		return PostgresGetStringOrdering(ArrayType::GetChildType(type));
	case LogicalTypeId::INVALID:
	case LogicalTypeId::UNKNOWN:
	case LogicalTypeId::ANY:
		return PostgresStringOrdering::NOT_COLLATABLE;
	default:
		if (TypeVisitor::Contains(type, LogicalTypeId::VARCHAR)) {
			return PostgresStringOrdering::NOT_COLLATABLE;
		}
		return PostgresStringOrdering::NONE;
	}
}

string PostgresSQLWriter::WriteFunctionCall(const string &function_name, const vector<FunctionArgument> &children,
                                            bool distinct, const string &order_by) {
	auto name = StringUtil::Lower(function_name);
	static const case_insensitive_map_t<vector<idx_t>> INTEGER_ARGUMENTS = {
	    {"left", {1}},      {"right", {1}}, {"lpad", {1}}, {"rpad", {1}}, {"repeat", {1}},   {"substring", {1, 2}},
	    {"substr", {1, 2}}, {"ntile", {0}}, {"lag", {1}},  {"lead", {1}}, {"nth_value", {1}}};
	auto integer_arguments = INTEGER_ARGUMENTS.find(name);
	if (integer_arguments != INTEGER_ARGUMENTS.end()) {
		// these functions only accept INTEGER arguments in Postgres
		if ((name == "lpad" || name == "rpad") && children.size() == 3) {
			Value fill;
			if (!PostgresCapabilities::TryGetConstantValue(children[2].GetExpression(), fill) || fill.IsNull() ||
			    StringValue::Get(fill.DefaultCastAs(LogicalType::VARCHAR)).empty()) {
				// DuckDB raises an error for an empty fill string, Postgres returns the string
				throw PostgresPushdownNotSupported("unsupported padding");
			}
		}
		vector<string> args;
		for (idx_t i = 0; i < children.size(); i++) {
			auto &child = children[i].GetExpression();
			auto arg = WriteExpression(child);
			bool is_integer_argument = false;
			for (auto index : integer_arguments->second) {
				is_integer_argument = is_integer_argument || index == i;
			}
			if (is_integer_argument) {
				Value value;
				if (PostgresCapabilities::TryGetConstantValue(child, value)) {
					auto integer_value = value.DefaultTryCastAs(LogicalType::INTEGER);
					if (!integer_value) {
						throw PostgresPushdownNotSupported("argument out of range");
					}
					arg = WriteConstant(*integer_value);
				} else {
					auto type = InferType(child);
					if (!PostgresIsIntegerType(type)) {
						throw PostgresPushdownNotSupported("unsupported argument type for " + name);
					}
					if (type.id() != LogicalTypeId::INTEGER) {
						arg = "CAST(" + arg + " AS INTEGER)";
					}
				}
			} else if (writes_view && i == 2 && (name == "lag" || name == "lead")) {
				// DuckDB casts the default to the type of the value
				arg = WriteCommonValue(child, InferType(children[0].GetExpression()));
			}
			args.push_back(std::move(arg));
		}
		if (name == "substring") {
			name = "substr";
		}
		return name + "(" + StringUtil::Join(args, ", ") + ")";
	}
	if ((name == "count_star" || name == "count") && children.empty()) {
		return "count(*)";
	}
	if (name == "string_agg" || name == "group_concat" || name == "listagg") {
		if (InferType(children[0].GetExpression()).id() != LogicalTypeId::VARCHAR) {
			throw PostgresPushdownNotSupported("unsupported string_agg argument");
		}
		string result =
		    "string_agg(" + string(distinct ? "DISTINCT " : "") + WriteExpression(children[0].GetExpression()) + ", ";
		// DuckDB's default separator is a comma
		result += children.size() > 1 ? WriteExpression(children[1].GetExpression()) : "','";
		return result + order_by + ")";
	}
	if (name == "array_agg" || name == "list") {
		if (!PostgresSupportsArrayElement(InferType(children[0].GetExpression()))) {
			throw PostgresPushdownNotSupported("unsupported array_agg argument");
		}
		name = "array_agg";
	}
	static const case_insensitive_set_t TYPE_CHECKED_AGGREGATES = {
	    "min",         "max",       "sum",       "avg",        "stddev",         "variance", "stddev_pop",
	    "stddev_samp", "var_pop",   "var_samp",  "bool_and",   "bool_or",        "corr",     "covar_pop",
	    "covar_samp",  "regr_avgx", "regr_avgy", "regr_count", "regr_intercept", "regr_r2",  "regr_slope",
	    "regr_sxx",    "regr_sxy",  "regr_syy"};
	if (TYPE_CHECKED_AGGREGATES.count(name) > 0 && !children.empty()) {
		// Postgres does not provide all aggregates for all types (e.g. min(BOOLEAN), avg(TIMESTAMP))
		for (auto &child : children) {
			auto type = InferType(child.GetExpression());
			bool supported;
			if (name == "min" || name == "max") {
				switch (type.id()) {
				case LogicalTypeId::VARCHAR:
				case LogicalTypeId::DATE:
				case LogicalTypeId::TIME:
				case LogicalTypeId::TIMESTAMP:
				case LogicalTypeId::TIMESTAMP_TZ:
				case LogicalTypeId::INTERVAL:
				case LogicalTypeId::ENUM:
					supported = true;
					break;
				case LogicalTypeId::BOOLEAN:
					// DuckDB orders false before true
					name = name == "min" ? "bool_and" : "bool_or";
					supported = true;
					break;
				default:
					supported = PostgresIsNumericType(type);
					break;
				}
			} else if (name == "sum" || name == "avg") {
				supported = PostgresIsNumericType(type) || type.id() == LogicalTypeId::INTERVAL;
			} else if (name == "bool_and" || name == "bool_or") {
				supported = type.id() == LogicalTypeId::BOOLEAN;
			} else {
				supported = PostgresIsNumericType(type);
			}
			if (!supported) {
				throw PostgresPushdownNotSupported("unsupported argument type for " + name);
			}
		}
		if (name == "sum" && children.size() == 1 &&
		    InferType(children[0].GetExpression()).id() == LogicalTypeId::FLOAT) {
			// Postgres sums REAL values in single precision, DuckDB in double precision
			return "sum(" + string(distinct ? "DISTINCT " : "") + "CAST(" +
			       WriteExpression(children[0].GetExpression()) + " AS DOUBLE PRECISION)" + order_by + ")";
		}
	}
	if (name == "bit_and" || name == "bit_or" || name == "bit_xor") {
		auto type = InferType(children[0].GetExpression());
		if (type.id() != LogicalTypeId::SMALLINT && type.id() != LogicalTypeId::INTEGER &&
		    type.id() != LogicalTypeId::BIGINT) {
			throw PostgresPushdownNotSupported("unsupported bitwise aggregate argument");
		}
	}
	if ((name == "length" || name == "len" || name == "char_length" || name == "character_length") &&
	    children.size() == 1) {
		return WriteLength("length", children[0].GetExpression());
	}
	if ((name == "strlen" || name == "octet_length") && children.size() == 1) {
		auto type = InferType(children[0].GetExpression());
		if (type.id() != LogicalTypeId::VARCHAR && type.id() != LogicalTypeId::BLOB) {
			throw PostgresPushdownNotSupported("unsupported octet_length argument");
		}
		return "octet_length(" + WriteExpression(children[0].GetExpression()) + ")";
	}
	if ((name == "concat" || name == "concat_ws") && !children.empty()) {
		string arguments;
		for (auto &child : children) {
			if (!PostgresHasIdenticalTextFormat(InferType(child.GetExpression()))) {
				// non-string arguments are formatted as text, which differs for e.g. doubles
				throw PostgresPushdownNotSupported("unsupported concat argument");
			}
			arguments += (arguments.empty() ? "" : ", ") + WriteStringOperand(child.GetExpression());
		}
		return name + "(" + arguments + ")";
	}
	if ((name == "starts_with" || name == "prefix") && children.size() == 2) {
		auto version = catalog.GetPostgresVersion();
		if (version < PostgresVersion(11, 0)) {
			return "(strpos(" + WriteArgumentList(children) + ") = 1)";
		}
		name = "starts_with";
	} else if (name == "trim" && children.size() == 2) {
		// DuckDB's trim(string, characters) is btrim in Postgres
		name = "btrim";
	} else if (name == "grouping_id") {
		name = "grouping";
	} else if (name == "rank_dense") {
		name = "dense_rank";
	} else if (name == "instr" || name == "position") {
		name = "strpos";
	} else if (name == "ifnull") {
		name = "coalesce";
	} else if (name == "substring") {
		name = "substr";
	}
	string result = name + "(";
	if (distinct) {
		result += "DISTINCT ";
	}
	if ((name == "min" || name == "max" || name == "greatest" || name == "least") && !catalog.HasBinaryCollation()) {
		// the result depends on the string ordering
		for (idx_t i = 0; i < children.size(); i++) {
			result += (i > 0 ? ", " : "") + WriteOrderedExpression(children[i].GetExpression());
		}
	} else {
		result += WriteArgumentList(children);
	}
	result += order_by;
	result += ")";
	return result;
}

string PostgresSQLWriter::WriteAggregate(const FunctionExpression &func, const string &name) {
	auto &children = func.GetArguments();
	vector<string> filters;
	if (func.Filter()) {
		filters.push_back(WriteExpression(*func.Filter()));
	}
	string order_by;
	if (func.OrderBy() && !func.OrderBy()->orders.empty()) {
		if (func.Distinct() && !catalog.HasBinaryCollation()) {
			// the ORDER BY expressions of a DISTINCT aggregate must appear in its arguments - the collation of
			// string keys cannot be pinned
			for (auto &order : func.OrderBy()->orders) {
				if (PostgresGetStringOrdering(InferType(*order.expression)) != PostgresStringOrdering::NONE) {
					throw PostgresPushdownNotSupported("the string ordering of the database differs from DuckDB's");
				}
			}
		}
		order_by = " ORDER BY " + WriteOrderList(func.OrderBy()->orders);
	}
	string result;
	if (name == "count_if" || name == "countif") {
		result = "count(CASE WHEN " + WriteExpression(children[0].GetExpression()) + " THEN 1 END)";
	} else if (name == "median" || name == "quantile" || name == "quantile_cont" || name == "quantile_disc") {
		auto &arg = children[0].GetExpression();
		auto type = InferType(arg);
		// DuckDB interpolates decimals (with truncation) and temporal types, while Postgres only interpolates
		// doubles - and DuckDB's median is only discrete for types that cannot be interpolated
		bool interpolated_as_double = PostgresIsNumericType(type) && type.id() != LogicalTypeId::DECIMAL;
		bool continuous = name == "quantile_cont" || name == "median";
		if (continuous && !interpolated_as_double && !(name == "median" && type.id() == LogicalTypeId::VARCHAR)) {
			throw PostgresPushdownNotSupported("unsupported quantile argument");
		}
		if (type.id() == LogicalTypeId::INVALID) {
			throw PostgresPushdownNotSupported("unsupported quantile argument");
		}
		continuous = continuous && interpolated_as_double;
		auto quantile = name == "median" ? string("0.5") : WriteExpression(children[1].GetExpression());
		result = string(continuous ? "percentile_cont(" : "percentile_disc(") + quantile + ") WITHIN GROUP (ORDER BY " +
		         WriteOrderedOperand(WriteExpression(arg), type) + ")";
	} else if (name == "arg_min" || name == "arg_max" || name == "min_by" || name == "max_by") {
		// the argument of the row with the minimum / maximum value - rows where either is NULL are ignored
		auto &arg = children[0].GetExpression();
		auto &val = children[1].GetExpression();
		if (!PostgresSupportsArrayElement(InferType(arg))) {
			throw PostgresPushdownNotSupported("unsupported arg_min / arg_max argument");
		}
		auto arg_str = WriteExpression(arg);
		auto val_str = WriteExpression(val);
		bool is_max = name == "arg_max" || name == "max_by";
		filters.push_back("(" + arg_str + " IS NOT NULL)");
		filters.push_back("(" + val_str + " IS NOT NULL)");
		result = "array_agg(" + arg_str + " ORDER BY " + WriteOrderedOperand(val_str, InferType(val)) +
		         (is_max ? " DESC" : " ASC") + ")";
		result += " FILTER (WHERE " + StringUtil::Join(filters, " AND ") + ")";
		return "(" + result + ")[1]";
	} else {
		result = WriteFunctionCall(name, children, func.Distinct(), order_by);
	}
	if (!filters.empty()) {
		result += " FILTER (WHERE " + StringUtil::Join(filters, " AND ") + ")";
	}
	return result;
}

string PostgresSQLWriter::WriteFunction(const FunctionExpression &func) {
	auto &children = func.GetArguments();
	auto name = StringUtil::Lower(func.FunctionName().GetIdentifierName());
	if (name == "mod") {
		name = "%";
	}
	if (func.Filter() || (func.OrderBy() && !func.OrderBy()->orders.empty()) || PostgresIsAggregateName(name)) {
		return WriteAggregate(func, name);
	}
	string special_result;
	if (TryWriteSpecialFunction(name, children, special_result)) {
		return special_result;
	}
	if (name == "~~" || name == "!~~") {
		// [NOT] LIKE - DuckDB's LIKE has no default escape character, while Postgres' default
		// escape character is backslash; disable it with an empty ESCAPE clause
		D_ASSERT(children.size() == 2);
		return "(" + WriteStringOperand(children[0].GetExpression()) + (name == "~~" ? " LIKE " : " NOT LIKE ") +
		       WriteStringOperand(children[1].GetExpression()) + " ESCAPE '')";
	}
	static const case_insensitive_set_t OPERATOR_NAMES = {"+", "-", "*", "/", "%", "||"};
	if (func.IsOperator() || OPERATOR_NAMES.count(name) > 0) {
		if (children.size() == 1) {
			return "(" + name + WriteExpression(children[0].GetExpression()) + ")";
		}
		if (children.size() == 2) {
			auto &left_expr = children[0].GetExpression();
			auto &right_expr = children[1].GetExpression();
			if (name == "/" || name == "%" || name == "||") {
				auto left_type = InferType(left_expr);
				auto right_type = InferType(right_expr);
				if (name == "/") {
					if (!PostgresIsNumericType(left_type) || !PostgresIsNumericType(right_type)) {
						throw PostgresPushdownNotSupported("unsupported division");
					}
					auto division = WriteDivision(left_expr, right_expr);
					bool is_float = IsFloatOperation({left_expr, right_expr});
					return is_float ? WriteResultCast(division, LogicalType::FLOAT) : division;
				}
				if (name == "%") {
					if (!HasDefaultDivisionSemantics()) {
						throw PostgresPushdownNotSupported("non-default division semantics");
					}
					// Postgres has no modulo for floating point numbers
					auto is_exact = [](const LogicalType &type) {
						return PostgresIsIntegerType(type) || type.id() == LogicalTypeId::DECIMAL;
					};
					auto type = InferType(func);
					// the type of a column of an outer query can be unknown
					bool is_unknown = type.id() == LogicalTypeId::INVALID && PostgresIsIntegerType(left_type) &&
					                  PostgresIsIntegerType(right_type);
					// DuckDB computes DECIMAL values with too many digits as DOUBLE
					if (!is_exact(left_type) || !is_exact(right_type) || (!is_unknown && !is_exact(type))) {
						throw PostgresPushdownNotSupported("unsupported modulo");
					}
				}
				if (name == "||") {
					// non-string operands are formatted as text, which differs for e.g. doubles - and DuckDB's
					// || on lists concatenates the lists
					if (!PostgresHasIdenticalTextFormat(left_type) || !PostgresHasIdenticalTextFormat(right_type) ||
					    (left_type.id() != LogicalTypeId::VARCHAR && right_type.id() != LogicalTypeId::VARCHAR)) {
						throw PostgresPushdownNotSupported("unsupported concatenation");
					}
					return "(" + WriteStringOperand(left_expr) + " || " + WriteStringOperand(right_expr) + ")";
				}
			}
			if (IsFloatOperation({left_expr, right_expr})) {
				return "(" + WriteCommonValue(left_expr, LogicalType::FLOAT) + " " + name + " " +
				       WriteCommonValue(right_expr, LogicalType::FLOAT) + ")";
			}
			return "(" + WriteExpression(left_expr) + " " + name + " " + WriteExpression(right_expr) + ")";
		}
		throw InternalException("PostgresSQLWriter: unsupported operator %s - should have been blocked by "
		                        "SupportsPushdown",
		                        name);
	}
	if (writes_view && (name == "greatest" || name == "least")) {
		string values;
		for (auto &child : children) {
			auto value = WriteCommonValue(child.GetExpression(), func);
			values += (values.empty() ? "" : ", ") + WriteOrderedOperand(value, InferType(func));
		}
		return name + "(" + values + ")";
	}
	return WriteFunctionCall(func.FunctionName().GetIdentifierName(), children, func.Distinct(), string());
}

static string PostgresWriteWindowBoundary(WindowBoundary boundary, const string &boundary_expr) {
	switch (boundary) {
	case WindowBoundary::UNBOUNDED_PRECEDING:
		return "UNBOUNDED PRECEDING";
	case WindowBoundary::UNBOUNDED_FOLLOWING:
		return "UNBOUNDED FOLLOWING";
	case WindowBoundary::CURRENT_ROW_ROWS:
	case WindowBoundary::CURRENT_ROW_RANGE:
	case WindowBoundary::CURRENT_ROW_GROUPS:
		return "CURRENT ROW";
	case WindowBoundary::EXPR_PRECEDING_ROWS:
	case WindowBoundary::EXPR_PRECEDING_RANGE:
	case WindowBoundary::EXPR_PRECEDING_GROUPS:
		return boundary_expr + " PRECEDING";
	case WindowBoundary::EXPR_FOLLOWING_ROWS:
	case WindowBoundary::EXPR_FOLLOWING_RANGE:
	case WindowBoundary::EXPR_FOLLOWING_GROUPS:
		return boundary_expr + " FOLLOWING";
	default:
		throw InternalException("PostgresSQLWriter: unsupported window boundary - should have been blocked by "
		                        "SupportsPushdown");
	}
}

static bool PostgresIsRowsBoundary(WindowBoundary boundary) {
	return boundary == WindowBoundary::CURRENT_ROW_ROWS || boundary == WindowBoundary::EXPR_PRECEDING_ROWS ||
	       boundary == WindowBoundary::EXPR_FOLLOWING_ROWS;
}

static bool PostgresIsGroupsBoundary(WindowBoundary boundary) {
	return boundary == WindowBoundary::CURRENT_ROW_GROUPS || boundary == WindowBoundary::EXPR_PRECEDING_GROUPS ||
	       boundary == WindowBoundary::EXPR_FOLLOWING_GROUPS;
}

//! Postgres requires RANGE offsets to have a type that matches the ORDER BY key (e.g. an integer offset for an integer
//! key, an interval for a date). Other offsets are cast to the type of the key when that does not change them.
string PostgresSQLWriter::WriteFrameOffset(const WindowExpression &window, const ParsedExpression &offset,
                                           const string &mode) {
	Value value;
	bool is_constant = PostgresCapabilities::TryGetConstantValue(offset, value);
	if (is_constant && value.IsNull()) {
		throw PostgresPushdownNotSupported("a frame with a NULL offset");
	}
	if (mode != "RANGE") {
		return WriteExpression(offset);
	}
	if (window.OrderBy().size() != 1) {
		throw PostgresPushdownNotSupported("RANGE frame with an offset requires a single ORDER BY key");
	}
	auto key_type = InferType(*window.OrderBy()[0].expression);
	interval_t interval;
	if (PostgresCapabilities::TryGetIntervalLiteral(offset, interval)) {
		value = Value::INTERVAL(interval);
	} else if (!is_constant) {
		throw PostgresPushdownNotSupported("non-constant RANGE frame offset");
	}
	if (value.type().id() == LogicalTypeId::INTERVAL) {
		interval = IntervalValue::Get(value);
		// Postgres ignores the months and days of the offset for a TIME
		bool is_ignored = key_type.id() == LogicalTypeId::TIME && (interval.months != 0 || interval.days != 0);
		if (is_ignored || (!PostgresIsDateTimeType(key_type) && key_type.id() != LogicalTypeId::INTERVAL)) {
			throw PostgresPushdownNotSupported("unsupported RANGE frame offset");
		}
		return WriteConstant(value);
	}
	if (!PostgresIsNumericType(key_type)) {
		throw PostgresPushdownNotSupported("unsupported RANGE frame offset");
	}
	auto cast_value = value.TryCastAs(context, key_type);
	bool has_float = value.type().IsFloating() || key_type.IsFloating();
	// DuckDB computes the frame of a FLOAT as FLOAT and the one of a DOUBLE offset as DOUBLE
	if ((has_float && key_type.id() != LogicalTypeId::DOUBLE) || !cast_value || *cast_value != value ||
	    !PostgresCapabilities::SupportsValue(*cast_value)) {
		throw PostgresPushdownNotSupported("unsupported RANGE frame offset");
	}
	return WriteConstant(*cast_value);
}

string PostgresSQLWriter::WriteWindow(const WindowExpression &window) {
	string result = WriteFunctionCall(window.FunctionName().GetIdentifierName(), window.GetArguments(),
	                                  window.Distinct(), string());
	if (window.Filter()) {
		result += " FILTER (WHERE " + WriteExpression(*window.Filter()) + ")";
	}
	result += " OVER (";
	string sep;
	if (!window.Partitions().empty()) {
		result += "PARTITION BY " + WriteExpressionList(window.Partitions());
		sep = " ";
	}
	if (!window.OrderBy().empty()) {
		result += sep + "ORDER BY " + WriteOrderList(window.OrderBy());
		sep = " ";
	}
	auto window_start = window.WindowStart();
	auto window_end = window.WindowEnd();
	if (!(window_start == WindowBoundary::UNBOUNDED_PRECEDING && window_end == WindowBoundary::CURRENT_ROW_RANGE &&
	      window.WindowExclude() == WindowExcludeMode::NO_OTHER)) {
		// non-default frame
		string mode = "RANGE";
		if (PostgresIsRowsBoundary(window_start) || PostgresIsRowsBoundary(window_end)) {
			mode = "ROWS";
		} else if (PostgresIsGroupsBoundary(window_start) || PostgresIsGroupsBoundary(window_end)) {
			mode = "GROUPS";
		}
		string start_expr = window.StartExpr() ? WriteFrameOffset(window, *window.StartExpr(), mode) : string();
		string end_expr = window.EndExpr() ? WriteFrameOffset(window, *window.EndExpr(), mode) : string();
		result += sep + mode;
		result += " BETWEEN " + PostgresWriteWindowBoundary(window_start, start_expr);
		result += " AND " + PostgresWriteWindowBoundary(window_end, end_expr);
		switch (window.WindowExclude()) {
		case WindowExcludeMode::NO_OTHER:
			break;
		case WindowExcludeMode::CURRENT_ROW:
			result += " EXCLUDE CURRENT ROW";
			break;
		case WindowExcludeMode::GROUP:
			result += " EXCLUDE GROUP";
			break;
		case WindowExcludeMode::TIES:
			result += " EXCLUDE TIES";
			break;
		}
	}
	result += ")";
	return result;
}

string PostgresSQLWriter::WriteOperator(const OperatorExpression &op) {
	auto &children = op.GetChildren();
	switch (op.GetExpressionType()) {
	case ExpressionType::OPERATOR_IS_NULL:
		return "(" + WriteExpression(*children[0]) + " IS NULL)";
	case ExpressionType::OPERATOR_IS_NOT_NULL:
		return "(" + WriteExpression(*children[0]) + " IS NOT NULL)";
	case ExpressionType::OPERATOR_NOT:
		return "(NOT " + WriteExpression(*children[0]) + ")";
	case ExpressionType::OPERATOR_COALESCE: {
		string values;
		for (auto &child : children) {
			values += (values.empty() ? "" : ", ") + WriteCommonValue(*child, op);
		}
		// only a grouping key is written as a COALESCE of one value
		return children.size() == 1 ? values : "COALESCE(" + values + ")";
	}
	case ExpressionType::OPERATOR_NULLIF:
		return "NULLIF(" + WriteExpressionList(children) + ")";
	case ExpressionType::GROUPING_FUNCTION:
		for (auto &child : children) {
			if (grouped_node && IsGroup(*grouped_node, *child) && GetTableScopeCount(*child) < table_scopes.size()) {
				// Postgres knows no aliases there and looks for a column of an outer query in that query
				throw PostgresPushdownNotSupported("GROUPING of a key without a column of its query");
			}
		}
		if (children.empty()) {
			throw PostgresPushdownNotSupported("GROUPING without a key");
		}
		return "GROUPING(" + WriteExpressionList(children) + ")";
	case ExpressionType::STRUCT_EXTRACT: {
		Identifier field(children[1]->Cast<ConstantExpression>().GetLiteral().ToValue().ToString());
		return WriteFields(WriteExpression(*children[0]), *children[0], {field}, 0);
	}
	case ExpressionType::COMPARE_IN:
	case ExpressionType::COMPARE_NOT_IN: {
		vector<reference<const ParsedExpression>> operands;
		for (auto &child : children) {
			operands.push_back(*child);
		}
		auto written = WriteComparisonOperands(operands);
		// Postgres computes the operand once for all values without a column and once for each other value
		idx_t operand_count = 0;
		bool has_constant = false;
		for (idx_t i = 1; i < children.size(); i++) {
			bool is_constant = !PostgresHasColumn(*children[i]) && !children[i]->HasSubquery();
			operand_count += is_constant && has_constant ? 0 : 1;
			has_constant = has_constant || is_constant;
		}
		if (writes_view && operand_count > 1) {
			PostgresVerifyRandomCalls(*children[0], written[0] + written[0]);
		}
		string result = "(" + written[0];
		result += op.GetExpressionType() == ExpressionType::COMPARE_IN ? " IN (" : " NOT IN (";
		for (idx_t i = 1; i < written.size(); i++) {
			if (i > 1) {
				result += ", ";
			}
			result += written[i];
		}
		result += "))";
		return result;
	}
	default:
		throw InternalException("PostgresSQLWriter: unsupported operator type - should have been blocked by "
		                        "SupportsPushdown");
	}
}

string PostgresSQLWriter::WriteCase(const CaseExpression &case_expr) {
	string result = "CASE";
	for (auto &check : case_expr.CaseChecks()) {
		result += " WHEN " + WriteExpression(*check.when_expr);
		result += " THEN " + WriteCommonValue(*check.then_expr, case_expr);
	}
	result += " ELSE " + WriteCommonValue(case_expr.Else(), case_expr);
	result += " END";
	return result;
}

static string PostgresComparisonOperator(ExpressionType type) {
	switch (type) {
	case ExpressionType::COMPARE_EQUAL:
		return "=";
	case ExpressionType::COMPARE_NOTEQUAL:
		return "<>";
	case ExpressionType::COMPARE_LESSTHAN:
		return "<";
	case ExpressionType::COMPARE_GREATERTHAN:
		return ">";
	case ExpressionType::COMPARE_LESSTHANOREQUALTO:
		return "<=";
	case ExpressionType::COMPARE_GREATERTHANOREQUALTO:
		return ">=";
	case ExpressionType::COMPARE_DISTINCT_FROM:
		return "IS DISTINCT FROM";
	case ExpressionType::COMPARE_NOT_DISTINCT_FROM:
		return "IS NOT DISTINCT FROM";
	default:
		throw InternalException("PostgresSQLWriter: unsupported comparison type - should have been blocked by "
		                        "SupportsPushdown");
	}
}

//! Write the operands of a comparison (or of IN / BETWEEN) - constants that are compared with an expression of a
//! different type are cast to the type DuckDB compares them as (with DuckDB's cast semantics)
vector<string> PostgresSQLWriter::WriteComparisonOperands(const vector<reference<const ParsedExpression>> &operands,
                                                          bool ordering) {
	// ordered strings require the type the operands are compared as
	bool pin_collation = ordering && !catalog.HasBinaryCollation();
	vector<Value> values(operands.size());
	vector<bool> is_constant(operands.size());
	bool any_constant = false;
	bool any_expression = false;
	for (idx_t i = 0; i < operands.size(); i++) {
		interval_t interval;
		if (PostgresCapabilities::TryGetIntervalLiteral(operands[i].get(), interval)) {
			values[i] = Value::INTERVAL(interval);
			is_constant[i] = true;
		} else {
			is_constant[i] = PostgresCapabilities::TryGetConstantValue(operands[i].get(), values[i]);
		}
		any_constant = any_constant || is_constant[i];
		any_expression = any_expression || !is_constant[i];
	}
	vector<string> result;
	if ((!any_constant || !any_expression) && !pin_collation && !IsFloatOperation(operands)) {
		for (auto &operand : operands) {
			result.push_back(WriteExpression(operand.get()));
		}
		return result;
	}
	vector<LogicalType> types;
	for (idx_t i = 0; i < operands.size(); i++) {
		types.push_back(is_constant[i] ? values[i].type() : InferType(operands[i].get()));
		if (types.back().id() == LogicalTypeId::INVALID) {
			throw PostgresPushdownNotSupported("cannot determine the type of a comparison operand");
		}
	}
	// the type DuckDB compares the operands as
	LogicalType target = types[0];
	for (idx_t i = 1; i < types.size(); i++) {
		if (!BoundComparisonExpression::TryBindComparison(context, target, types[i], target,
		                                                  ExpressionType::COMPARE_EQUAL)) {
			throw PostgresPushdownNotSupported("operands cannot be compared");
		}
	}
	// Postgres ignores the trailing blanks when it compares a CHARACTER(n) column with a string constant, DuckDB
	// reads the column without them and compares it as a string, so that it is never equal to a constant that
	// ends with a blank. The operands that are compared with such a constant are cast to TEXT, that is the value
	// DuckDB reads: the constant is compared as TEXT then (the cast of the constant is not enough for an IN list)
	bool has_trailing_blanks = false;
	if (target.id() == LogicalTypeId::VARCHAR) {
		for (idx_t i = 0; i < operands.size(); i++) {
			if (!is_constant[i] || values[i].IsNull() || values[i].type().id() != LogicalTypeId::VARCHAR) {
				continue;
			}
			auto &str = StringValue::Get(values[i]);
			has_trailing_blanks = has_trailing_blanks || (!str.empty() && str.back() == ' ');
		}
	}
	for (idx_t i = 0; i < operands.size(); i++) {
		if (is_constant[i]) {
			if (values[i].type() == target || values[i].IsNull()) {
				result.push_back(WriteExpression(operands[i].get()));
				continue;
			}
			auto cast_value = values[i].TryCastAs(context, target);
			if (!cast_value || !PostgresCapabilities::SupportsValue(*cast_value)) {
				// DuckDB raises an error
				throw PostgresPushdownNotSupported("constant cannot be converted to the compared type");
			}
			result.push_back(WriteConstant(*cast_value));
		} else if (writes_view && types[i] != target) {
			result.push_back(WriteCommonValue(operands[i].get(), target));
		} else {
			auto expr_str = WriteExpression(operands[i].get());
			if (types[i] != target) {
				expr_str = WriteCast(expr_str, types[i], target);
			} else if (has_trailing_blanks) {
				expr_str = "CAST(" + expr_str + " AS TEXT)";
			}
			result.push_back(std::move(expr_str));
		}
	}
	if (pin_collation) {
		// the collation of one operand applies to the comparison
		result[0] = WriteOrderedOperand(result[0], target);
	}
	for (idx_t i = 1; pin_collation && writes_view && i < result.size(); i++) {
		if (!is_constant[i]) {
			// e.g. the result of max() has a collation of its own, BETWEEN needs the parentheses
			result[i] = "(" + WriteOrderedOperand(result[i], target) + ")";
		}
	}
	return result;
}

//! Write an operand of a string operation (e.g. LIKE) - DuckDB converts other types to VARCHAR
string PostgresSQLWriter::WriteStringOperand(const ParsedExpression &expr) {
	auto type = InferType(expr);
	auto expr_str = WriteExpression(expr);
	if (type.id() == LogicalTypeId::VARCHAR || type.id() == LogicalTypeId::SQLNULL) {
		return expr_str;
	}
	if (type.id() == LogicalTypeId::INVALID) {
		throw PostgresPushdownNotSupported("cannot determine the type of a string operand");
	}
	return WriteCast(expr_str, type, LogicalType::VARCHAR);
}

string PostgresSQLWriter::WriteOrderedOperand(const string &expr_str, const LogicalType &type) {
	if (catalog.HasBinaryCollation()) {
		// the database orders strings like DuckDB
		return expr_str;
	}
	switch (PostgresGetStringOrdering(type)) {
	case PostgresStringOrdering::NONE:
		return expr_str;
	case PostgresStringOrdering::COLLATABLE: {
		// the cast makes the expression collatable - values that DuckDB reads as VARCHAR are not necessarily
		// strings in Postgres (e.g. JSON or enum columns)
		bool is_list = type.id() == LogicalTypeId::LIST || type.id() == LogicalTypeId::ARRAY;
		return "CAST(" + expr_str + (is_list ? " AS TEXT[])" : " AS TEXT)") + " COLLATE \"C\"";
	}
	default:
		throw PostgresPushdownNotSupported("the string ordering of the database differs from DuckDB's");
	}
}

string PostgresSQLWriter::RestoreCollation(const string &call, const Identifier &function_name,
                                           const ParsedExpression &expr) {
	static const case_insensitive_set_t ORDERED_FUNCTIONS = {"min",    "max",      "greatest",     "least",
	                                                         "median", "quantile", "quantile_disc"};
	if (!writes_view || catalog.HasBinaryCollation() ||
	    ORDERED_FUNCTIONS.count(function_name.GetIdentifierName()) == 0 ||
	    PostgresGetStringOrdering(InferType(expr)) != PostgresStringOrdering::COLLATABLE) {
		return call;
	}
	// with the pinned collation of the arguments e.g. lower() would only know the letters of ASCII
	return "(" + call + " COLLATE \"default\")";
}

string PostgresSQLWriter::WriteOrderedExpression(const ParsedExpression &expr) {
	auto expr_str = WriteExpression(expr);
	if (catalog.HasBinaryCollation()) {
		return expr_str;
	}
	return WriteOrderedOperand(expr_str, InferType(expr));
}

string PostgresSQLWriter::WriteSubquery(const SubqueryExpression &subquery) {
	auto &node = *subquery.Subquery()->node;
	switch (subquery.GetSubqueryType()) {
	case SubqueryType::EXISTS:
		return "EXISTS(" + WriteQueryNode(node) + ")";
	case SubqueryType::NOT_EXISTS:
		return "NOT EXISTS(" + WriteQueryNode(node) + ")";
	case SubqueryType::SCALAR:
		return "(" + WriteQueryNode(node) + ")";
	case SubqueryType::ANY: {
		auto comparison_type = subquery.GetComparisonType();
		bool ordering =
		    comparison_type != ExpressionType::COMPARE_EQUAL && comparison_type != ExpressionType::COMPARE_NOTEQUAL;
		auto child = ordering ? WriteOrderedExpression(*subquery.GetChild()) : WriteExpression(*subquery.GetChild());
		auto type = writes_view ? InferType(*subquery.GetChild()) : LogicalType(LogicalTypeId::INVALID);
		if (writes_view && (may_have_float || type.id() == LogicalTypeId::DECIMAL)) {
			auto types = InferQueryTypes(node);
			auto other = types.size() == 1 ? types[0] : LogicalType(LogicalTypeId::INVALID);
			bool has_double = type.id() == LogicalTypeId::DOUBLE || other.id() == LogicalTypeId::DOUBLE;
			bool has_float = type.id() == LogicalTypeId::FLOAT || other.id() == LogicalTypeId::FLOAT;
			if (type.id() != other.id() && !has_double && has_float) {
				// DuckDB compares FLOAT values, Postgres DOUBLE PRECISION values
				throw PostgresPushdownNotSupported("a comparison of a FLOAT with a subquery");
			}
			if (type.id() == LogicalTypeId::DECIMAL && other.id() == LogicalTypeId::DECIMAL) {
				auto common_type = LogicalType::MaxLogicalType(context, type, other);
				if (DecimalType::GetScale(common_type) < DecimalType::GetScale(type) ||
				    DecimalType::GetScale(common_type) < DecimalType::GetScale(other)) {
					// DuckDB rounds the values to a type of at most 38 digits
					throw PostgresPushdownNotSupported("a comparison of DECIMAL values with a subquery");
				}
			}
		}
		return "(" + child + " " + PostgresComparisonOperator(comparison_type) + " ANY(" + WriteQueryNode(node) + "))";
	}
	default:
		throw InternalException("PostgresSQLWriter: unsupported subquery type - should have been blocked by "
		                        "SupportsPushdown");
	}
}

string PostgresSQLWriter::WriteExpression(const ParsedExpression &expr) {
	auto node = grouped_node;
	auto queries = outer_queries;
	unique_ptr<ParsedExpression> expression;
	if (!grouping_keys.empty() || !queries.empty()) {
		expression = expr.Copy();
		RemoveTableNames(expression);
	}
	bool is_aggregate = PostgresIsAggregateCall(expr);
	if (is_aggregate || (node && expr.HasSubquery() && IsGroup(*node, expr))) {
		// an aggregate and a group read the rows before they are grouped
		grouped_node = nullptr;
	}
	if (is_aggregate && !queries.empty()) {
		// it is computed over the rows of the innermost query that it reads a column of
		auto table_scope_count = GetTableScopeCount(expr);
		while (!outer_queries.empty() && outer_queries.back().query.get().table_scope_count >= table_scope_count) {
			outer_queries.pop_back();
		}
	}
	optional_ptr<const GroupKey> outer_key;
	for (auto &outer : outer_queries) {
		auto key = FindKey(outer.query, expr, *expression);
		if (key) {
			// DuckDB takes the group, not the columns in it
			outer.is_having = false;
			if (!key->is_computed) {
				outer_key = key;
			}
		} else if (expr.GetExpressionClass() == ExpressionClass::COLUMN_REF) {
			auto column = FindQueryColumn(expr.Cast<ColumnRefExpression>().ColumnNames(), table_scopes.size());
			if (outer.is_having) {
				VerifyHavingColumn(outer.query, column);
			}
			if (PostgresCapabilities::HasCoalescingJoin(outer.query.get().node) && !IsReadable(outer.query, column)) {
				// e.g. a column that Postgres merges with one of another type
				throw PostgresPushdownNotSupported("a GROUP BY expression of an outer query");
			}
		}
	}
	auto result = WriteExpressionNode(expr);
	grouped_node = node;
	outer_queries = std::move(queries);
	if (outer_key && !(outer_key->finds_column && PostgresIsColumn(result))) {
		throw PostgresPushdownNotSupported("a GROUP BY expression of an outer query");
	}
	if (expr.GetExpressionClass() == ExpressionClass::WINDOW) {
		return RestoreCollation(result, expr.Cast<WindowExpression>().FunctionName(), expr);
	}
	for (auto &key : grouping_keys) {
		if (!expression->Equals(*key.expression)) {
			continue;
		}
		if (key.expression->GetExpressionClass() == ExpressionClass::COLUMN_REF) {
			vector<QueryColumn> columns;
			CollectQueryColumns(expr, columns);
			if (!(columns == key.columns)) {
				// another table has a column with this name
				continue;
			}
			if (key.coalesce_count > 0 && PostgresIsColumn(result)) {
				result = WriteKeyColumn(key.expr, expr);
			}
		}
		// Postgres does not find the key a > 1 in NOT (a > 1) and finds the key a = 1 in a IN (1)
		return StringUtil::Repeat("COALESCE(", key.coalesce_count) + result + string(key.coalesce_count, ')');
	}
	return result;
}

string PostgresSQLWriter::WriteKeyColumn(const ParsedExpression &key, const ParsedExpression &column) {
	auto result = WriteExpressionNode(key);
	if (!StringUtil::StartsWith(result, "CAST(")) {
		return result;
	}
	InferViewType(column);
	auto read_type = PostgresQueryColumnReadType(InferTypeInternal(column));
	if (!StringUtil::EndsWith(result, " AS " + read_type + ")")) {
		// the cast belongs to a column of another table with this name
		throw PostgresPushdownNotSupported("ambiguous column reference " + column.ToString());
	}
	return result;
}

string PostgresSQLWriter::WriteExpressionNode(const ParsedExpression &expr) {
	switch (expr.GetExpressionClass()) {
	case ExpressionClass::CONSTANT:
		return WriteConstant(expr.Cast<ConstantExpression>().GetLiteral().ToValue());
	case ExpressionClass::COLUMN_REF:
		if (writes_view) {
			VerifyViewColumn(expr.Cast<ColumnRefExpression>());
			auto column = FindMergedColumn(expr.Cast<ColumnRefExpression>());
			if (column) {
				return WriteExpressionNode(*column);
			}
		} else if (expr.Cast<ColumnRefExpression>().IsQualified()) {
			VerifyField(expr.Cast<ColumnRefExpression>().ColumnNames());
		}
		return WriteColumnRef(expr.Cast<ColumnRefExpression>());
	case ExpressionClass::STAR: {
		auto &star = expr.Cast<StarExpression>();
		if (!star.RelationName().empty()) {
			if (table_bindings.count(star.RelationName().GetIdentifierName()) == 0) {
				throw PostgresPushdownNotSupported("the fields of a struct as columns");
			}
			VerifyField({star.RelationName()});
			// qualified star (e.g. t.*)
			return WriteTableName(star.RelationName()) + ".*";
		}
		return "*";
	}
	case ExpressionClass::FUNCTION: {
		interval_t interval;
		if (PostgresCapabilities::TryGetIntervalLiteral(expr, interval)) {
			return WriteConstant(Value::INTERVAL(interval));
		}
		auto &func = expr.Cast<FunctionExpression>();
		auto result = RestoreCollation(WriteFunction(func), func.FunctionName(), expr);
		return writes_view ? PostgresVerifyRandomCalls(expr, std::move(result)) : result;
	}
	case ExpressionClass::WINDOW:
		return WriteWindow(expr.Cast<WindowExpression>());
	case ExpressionClass::COMPARISON: {
		auto &comparison = expr.Cast<ComparisonExpression>();
		vector<reference<const ParsedExpression>> operands {comparison.Left(), comparison.Right()};
		bool ordering = expr.GetExpressionType() != ExpressionType::COMPARE_EQUAL &&
		                expr.GetExpressionType() != ExpressionType::COMPARE_NOTEQUAL &&
		                expr.GetExpressionType() != ExpressionType::COMPARE_DISTINCT_FROM &&
		                expr.GetExpressionType() != ExpressionType::COMPARE_NOT_DISTINCT_FROM;
		auto written = WriteComparisonOperands(operands, ordering);
		return "(" + written[0] + " " + PostgresComparisonOperator(expr.GetExpressionType()) + " " + written[1] + ")";
	}
	case ExpressionClass::CONJUNCTION: {
		auto &conjunction = expr.Cast<ConjunctionExpression>();
		auto op = expr.GetExpressionType() == ExpressionType::CONJUNCTION_AND ? " AND " : " OR ";
		string conditions;
		for (auto &child : conjunction.GetChildren()) {
			conditions += (conditions.empty() ? "" : op) + WriteExpression(*child);
		}
		return "(" + conditions + ")";
	}
	case ExpressionClass::OPERATOR:
		return WriteOperator(expr.Cast<OperatorExpression>());
	case ExpressionClass::CASE:
		return WriteCase(expr.Cast<CaseExpression>());
	case ExpressionClass::CAST: {
		auto &cast_expr = expr.Cast<CastExpression>();
		auto target_type = PostgresCapabilities::ResolveType(cast_expr.TargetType());
		if (cast_expr.Child().GetExpressionClass() == ExpressionClass::CONSTANT) {
			// casts of literals are evaluated locally with the settings of the session (e.g. the time zone) and
			// serialized as the resulting value
			auto value = cast_expr.Child().Cast<ConstantExpression>().GetLiteral().ToValue();
			auto cast_result = value.TryCastAs(context, target_type);
			if (!cast_result) {
				throw InternalException("PostgresSQLWriter: cast of literal failed - should have been blocked by "
				                        "SupportsPushdown");
			}
			auto constant = WriteConstant(*cast_result);
			if (writes_view && target_type.id() == LogicalTypeId::VARCHAR) {
				// a literal without a type has none in e.g. array_agg
				return "CAST(" + constant + " AS " + WriteType(target_type) + ")";
			}
			if (writes_view && PostgresIsIntegerType(target_type)) {
				// Postgres takes the type of an integer from its value and cannot compute with an OID
				bool is_oid = target_type.id() == LogicalTypeId::UINTEGER;
				return WriteResultCast(constant, is_oid ? LogicalType::BIGINT : target_type);
			}
			return constant;
		}
		auto result = WriteCast(cast_expr.Child(), target_type);
		return writes_view ? PostgresVerifyRandomCalls(expr, std::move(result)) : result;
	}
	case ExpressionClass::BETWEEN: {
		auto &between = expr.Cast<BetweenExpression>();
		vector<reference<const ParsedExpression>> operands {between.Input(), between.LowerBound(),
		                                                    between.UpperBound()};
		auto written = WriteComparisonOperands(operands, true);
		if (writes_view) {
			// Postgres computes the operand for each bound
			PostgresVerifyRandomCalls(between.Input(), written[0] + written[0]);
		}
		return "(" + written[0] + " BETWEEN " + written[1] + " AND " + written[2] + ")";
	}
	case ExpressionClass::SUBQUERY:
		return WriteSubquery(expr.Cast<SubqueryExpression>());
	default:
		throw InternalException("PostgresSQLWriter: unsupported expression class - should have been blocked by "
		                        "SupportsPushdown");
	}
}

//===--------------------------------------------------------------------===//
// Table references
//===--------------------------------------------------------------------===//
string PostgresSQLWriter::WriteTableAlias(const TableRef &ref) {
	string result;
	if (!ref.alias.empty()) {
		result += " AS " + WriteIdentifier(ref.alias);
	}
	if (!ref.column_name_alias.empty()) {
		result += "(";
		for (idx_t i = 0; i < ref.column_name_alias.size(); i++) {
			if (i > 0) {
				result += ", ";
			}
			result += WriteIdentifier(ref.column_name_alias[i]);
		}
		result += ")";
	}
	return result;
}

string PostgresSQLWriter::WriteTableRef(const TableRef &ref, bool lateral) {
	if (writes_view) {
		VerifyViewTable(ref);
	}
	if (!table_scopes.back().empty() && table_scopes.back().back().get().get() == &ref) {
		// a query in the FROM clause does not know its own columns
		auto table = table_scopes.back().back();
		table_scopes.back().pop_back();
		auto result = WriteTableRef(ref, lateral);
		table_scopes.back().push_back(table);
		return result;
	}
	switch (ref.type) {
	case TableReferenceType::BASE_TABLE: {
		auto &base = ref.Cast<BaseTableRef>();
		string result;
		auto name = WriteIdentifier(base.Table());
		if (IsCTEReference(base)) {
			result = WriteIdentifier(base.Table());
			auto cte_name = WriteCTEName(base.Table());
			if (cte_name != result) {
				result = ref.alias.empty() ? cte_name + " AS " + result : cte_name;
			}
		} else {
			auto table = LookupTable(base);
			if (table) {
				auto table_name = PostgresUtils::WriteIdentifier(table->name.GetIdentifierName());
				result =
				    PostgresUtils::WriteIdentifier(table->ParentSchema().name.GetIdentifierName()) + "." + table_name;
				if (ref.alias.empty() && table_name != name) {
					// the columns have the name of the table in the spelling of the query
					result += " AS " + name;
				}
			} else {
				if (!base.GetQualifiedName().Schema().empty()) {
					result += WriteIdentifier(base.GetQualifiedName().Schema()) + ".";
				}
				result += WriteIdentifier(base.Table());
			}
		}
		auto alias = WriteTableAlias(ref);
		if (alias.empty() && !ref.column_name_alias.empty()) {
			// a column alias list requires a table alias
			alias = " AS " + WriteIdentifier(base.Table()) + alias;
		}
		return result + alias;
	}
	case TableReferenceType::JOIN: {
		auto &join = ref.Cast<JoinRef>();
		if (join.type == JoinType::SEMI || join.type == JoinType::ANTI) {
			// the condition of a LATERAL subquery finds the tables on its left
			left_tables.emplace_back();
			// a SEMI / ANTI join filters the left side - which keeps the name it is bound to
			auto &left = *join.left;
			Identifier binding_name = left.alias.empty() && left.type == TableReferenceType::BASE_TABLE
			                              ? left.Cast<BaseTableRef>().Table()
			                              : left.alias;
			string result = "(SELECT * FROM " + WriteTableRef(left) + " WHERE ";
			PostgresJoinScope scope(table_scopes, join);
			result += join.type == JoinType::SEMI ? "EXISTS" : "NOT EXISTS";
			result += " (SELECT 1 FROM " + WriteTableRef(*join.right, true) + " WHERE " +
			          WriteExpression(*join.condition) + ")) AS " + WriteIdentifier(binding_name);
			if (!left.column_name_alias.empty()) {
				throw PostgresPushdownNotSupported("SEMI / ANTI join with column aliases");
			}
			left_tables.pop_back();
			return (lateral ? "LATERAL " : "") + result + WriteTableAlias(ref);
		}
		VerifyLateralColumns(*join.left, lateral);
		string result = "(" + WriteTableRef(*join.left, lateral) + " ";
		bool lateral_right = false;
		if (join.ref_type == JoinRefType::CROSS) {
			result += "CROSS JOIN ";
			lateral_right = true;
		} else if (join.ref_type == JoinRefType::REGULAR || join.ref_type == JoinRefType::NATURAL) {
			if (join.ref_type == JoinRefType::NATURAL && !writes_view) {
				result += "NATURAL ";
			}
			switch (join.type) {
			case JoinType::INNER:
				result += "INNER JOIN ";
				lateral_right = true;
				break;
			case JoinType::LEFT:
				result += "LEFT JOIN ";
				lateral_right = true;
				break;
			case JoinType::RIGHT:
				result += "RIGHT JOIN ";
				break;
			case JoinType::OUTER:
				result += "FULL OUTER JOIN ";
				break;
			default:
				throw InternalException("PostgresSQLWriter: unsupported join type - should have been blocked by "
				                        "SupportsPushdown");
			}
		} else {
			throw InternalException("PostgresSQLWriter: unsupported join ref type - should have been blocked by "
			                        "SupportsPushdown");
		}
		if (left_tables.back().tables.empty()) {
			left_tables.back().table_scope_count = table_scopes.size();
		}
		left_tables.back().tables.push_back(join.left);
		table_scopes.emplace_back();
		if (lateral_right) {
			table_scopes.back().push_back(join.left);
		}
		auto using_clause = writes_view ? string() : WriteUsingClause(join);
		// DuckDB detects lateral references automatically - Postgres requires the LATERAL keyword
		lateral_right = lateral || lateral_right;
		VerifyLateralColumns(*join.right, lateral_right);
		result += WriteTableRef(*join.right, lateral_right);
		table_scopes.pop_back();
		left_tables.back().tables.pop_back();
		PostgresJoinScope scope(table_scopes, join);
		if (join.condition) {
			VerifyJoinCondition(join);
			result += " ON " + WriteExpression(*join.condition);
		} else if (writes_view && (join.ref_type == JoinRefType::NATURAL || !join.using_columns.empty())) {
			// Postgres compares and returns the columns of a USING clause in other types
			result += " ON " + WriteMergeCondition(join);
		} else if (!join.using_columns.empty()) {
			result += using_clause;
		} else if (join.ref_type == JoinRefType::REGULAR) {
			// an INNER JOIN without a condition
			result += " ON TRUE";
		}
		result += ")";
		return result + WriteTableAlias(ref);
	}
	case TableReferenceType::SUBQUERY: {
		auto &subquery = ref.Cast<SubqueryRef>();
		string result = lateral ? "LATERAL (" : "(";
		result += WriteQueryNode(*subquery.subquery->node) + ")";
		if (subquery.alias.empty()) {
			// older Postgres versions require an alias for every subquery
			string alias = "unnamed_subquery";
			if (unnamed_subquery_index > 0) {
				alias += to_string(unnamed_subquery_index);
			}
			unnamed_subquery_index++;
			result += " AS " + WriteIdentifier(alias);
		}
		return result + WriteTableAlias(ref);
	}
	case TableReferenceType::EXPRESSION_LIST: {
		auto &expression_list = ref.Cast<ExpressionListRef>();
		auto types = writes_view ? GetValuesTypes(expression_list) : vector<LogicalType>();
		string result = "(VALUES ";
		for (idx_t row = 0; row < expression_list.values.size(); row++) {
			if (row > 0) {
				result += ", ";
			}
			result += "(" + WriteValuesRow(expression_list.values[row], types) + ")";
		}
		result += ")";
		// name the relation and its columns the way DuckDB does (Postgres names the columns column1, ...)
		result += " AS " + WriteIdentifier(PostgresTableName(ref)) + "(";
		auto column_count = expression_list.values[0].size();
		for (idx_t col = 0; col < column_count; col++) {
			if (col > 0) {
				result += ", ";
			}
			if (col < ref.column_name_alias.size()) {
				result += WriteIdentifier(ref.column_name_alias[col]);
			} else if (col < expression_list.expected_names.size()) {
				result += WriteIdentifier(expression_list.expected_names[col]);
			} else {
				result += WriteIdentifier("col" + to_string(col));
			}
		}
		return result + ")";
	}
	case TableReferenceType::TABLE_FUNCTION: {
		auto &table_function = ref.Cast<TableFunctionRef>();
		auto &func = table_function.function->Cast<FunctionExpression>();
		auto name = StringUtil::Lower(func.FunctionName().GetIdentifierName());
		auto &children = func.GetArguments();
		vector<LogicalType> types;
		for (auto &child : children) {
			types.push_back(InferType(child.GetExpression()));
		}
		bool integers = true;
		for (auto &type : types) {
			integers = integers && PostgresIsIntegerType(type);
		}
		auto bigint = [&](idx_t i) {
			return "CAST(" + WriteExpression(children[i].GetExpression()) + " AS BIGINT)";
		};
		string result = lateral ? "LATERAL " : "";
		if (name == "range" && integers) {
			// DuckDB's range excludes the upper bound
			string start = children.size() == 1 ? "CAST(0 AS BIGINT)" : bigint(0);
			string end = children.size() == 1 ? bigint(0) : bigint(1);
			int64_t step = 1;
			if (children.size() == 3) {
				Value step_value;
				PostgresCapabilities::TryGetConstantValue(children[2].GetExpression(), step_value);
				step = BigIntValue::Get(step_value.DefaultCastAs(LogicalType::BIGINT));
			}
			result += "generate_series(" + start + ", " + end + (step > 0 ? " - 1" : " + 1");
			result += children.size() == 3 ? ", " + bigint(2) + ")" : ")";
		} else if (name == "generate_series" && integers) {
			result += "generate_series(" + bigint(0) + ", " + bigint(1) +
			          (children.size() == 3 ? ", " + bigint(2) : "") + ")";
		} else if (name == "generate_series" && children.size() == 3 && types[0].id() == LogicalTypeId::TIMESTAMP &&
		           types[1].id() == LogicalTypeId::TIMESTAMP && types[2].id() == LogicalTypeId::INTERVAL) {
			result += "generate_series(" + WriteArgumentList(children) + ")";
		} else {
			throw PostgresPushdownNotSupported("unsupported table function arguments");
		}
		auto column_names = ref.column_name_alias;
		if (table_function.with_ordinality == OrdinalityType::WITH_ORDINALITY) {
			if (writes_view && column_names.size() == 1 && column_names[0] == "ordinality") {
				// DuckDB names the second column ordinality0
				throw PostgresPushdownNotSupported("the column name ordinality");
			}
			result += " WITH ORDINALITY";
			if (writes_view && column_names.size() < 2) {
				// a table of the query can have a column with the name in another case
				column_names.resize(1, ref.alias.empty() ? Identifier(name) : ref.alias);
				column_names.emplace_back("ordinality");
			}
		}
		// a single-column table function is named after the function by default
		result += " AS " + WriteIdentifier(PostgresTableName(ref));
		if (!column_names.empty()) {
			result += "(";
			for (idx_t i = 0; i < column_names.size(); i++) {
				if (i > 0) {
					result += ", ";
				}
				result += WriteIdentifier(column_names[i]);
			}
			result += ")";
		}
		return result;
	}
	default:
		throw InternalException("PostgresSQLWriter: unsupported table ref type - should have been blocked by "
		                        "SupportsPushdown");
	}
}

//===--------------------------------------------------------------------===//
// Result modifiers
//===--------------------------------------------------------------------===//
//! Integer literals in ORDER BY / GROUP BY / DISTINCT ON are positional references - other constants (e.g. a cast of
//! an integer literal) are written as typed literals, so that Postgres does not interpret them as positions either
string PostgresSQLWriter::WriteOrderingKey(const ParsedExpression &expr) {
	Value value;
	if (expr.GetExpressionClass() != ExpressionClass::CONSTANT &&
	    PostgresCapabilities::TryGetConstantValue(expr, value)) {
		return "CAST(" + WriteConstant(value) + " AS " + WriteType(value.type()) + ")";
	}
	auto result = WriteExpression(expr);
	if (expr.GetExpressionClass() != ExpressionClass::CONSTANT &&
	    result.find_first_not_of("(-0123456789)") == string::npos) {
		// e.g. round(2, 0) is written as an integer
		return "CAST(" + result + " AS NUMERIC)";
	}
	return result;
}

//! A result column an ORDER BY key refers to by position or by alias - identified by its position in the result, by the
//! select-list entry producing it, or by both: a star in the select list hides which entry produces which position
struct PostgresOrderedColumn {
	//! the select-list entry producing the column, nullptr if the column is one a star expands to
	optional_ptr<const ParsedExpression> entry;
	//! the 1-based position of the column in the result, invalid if a star precedes the entry
	optional_idx position;
};

//! The index of the first star of a select list, its size if there is none - only the entries before it are at the
//! result position matching their index
static idx_t PostgresFirstStar(const vector<unique_ptr<ParsedExpression>> &select_list) {
	for (idx_t i = 0; i < select_list.size(); i++) {
		if (select_list[i]->GetExpressionClass() == ExpressionClass::STAR) {
			return i;
		}
	}
	return select_list.size();
}

//! The result column that a position in an ORDER BY refers to, returns false if the key is not a position
static bool PostgresTryGetOrderedPosition(const ParsedExpression &key,
                                          const vector<unique_ptr<ParsedExpression>> &select_list,
                                          PostgresOrderedColumn &column) {
	if (key.GetExpressionClass() != ExpressionClass::CONSTANT) {
		return false;
	}
	auto value = key.Cast<ConstantExpression>().GetLiteral().ToValue();
	if (!value.type().IsIntegral()) {
		return false;
	}
	auto first_star = PostgresFirstStar(select_list);
	auto position = value.GetValue<int64_t>();
	if (position < 1 || (first_star == select_list.size() && position > static_cast<int64_t>(select_list.size()))) {
		// DuckDB raises the error
		throw PostgresPushdownNotSupported("ORDER BY position out of range");
	}
	column.position = static_cast<idx_t>(position);
	if (column.position.GetIndex() <= first_star) {
		column.entry = select_list[column.position.GetIndex() - 1].get();
	}
	return true;
}

//! Whether an expression is a name that can be the one of a result
static bool PostgresIsResultName(const ParsedExpression &expr) {
	return expr.GetExpressionClass() == ExpressionClass::COLUMN_REF &&
	       ExpressionBinder::IsPotentialAlias(expr.Cast<ColumnRefExpression>());
}

//! Whether a written expression is a single quoted name
static bool PostgresIsNameAlone(const string &str) {
	auto name = StringUtil::Replace(str, "\"\"", "");
	return name[0] == '"' && name.find('"', 1) == name.size() - 1;
}

//! The select-list entry with an alias, the last one if several have it
static optional_idx PostgresFindAlias(const vector<unique_ptr<ParsedExpression>> &select_list, const Identifier &name) {
	optional_idx result;
	for (idx_t i = 0; i < select_list.size(); i++) {
		if (select_list[i]->GetAlias() == name) {
			result = i;
		}
	}
	return result;
}

//! The names of the entries of a select list, not of the columns that a star stands for
static vector<Identifier> PostgresEntryNames(const vector<unique_ptr<ParsedExpression>> &select_list) {
	vector<Identifier> result;
	for (auto &entry : select_list) {
		result.push_back(entry->GetName());
	}
	return result;
}

//! Whether an expression is an entry of a select list, not a column that one of its stars stands for
static bool PostgresIsEntry(const vector<unique_ptr<ParsedExpression>> &select_list, const ParsedExpression &expr) {
	return std::any_of(select_list.begin(), select_list.end(),
	                   [&](const unique_ptr<ParsedExpression> &entry) { return entry.get() == &expr; });
}

static idx_t PostgresCountName(const vector<Identifier> &names, const Identifier &name) {
	return NumericCast<idx_t>(std::count(names.begin(), names.end(), name));
}

bool PostgresSQLWriter::GetStarNames(const SelectNode &select, const Identifier &relation, vector<Identifier> &names,
                                     bool with_outer) {
	vector<reference<const BaseTableRef>> tables;
	bool is_known = true;
	CollectScopeTables(*select.from_table, tables, is_known);
	for (auto &base : tables) {
		auto table = LookupTable(base.get());
		if (!table || !base.get().column_name_alias.empty()) {
			is_known = false;
			break;
		}
		auto &binding = base.get().alias.empty() ? base.get().Table() : base.get().alias;
		if (relation.empty() || relation == binding) {
			for (auto &column : table->GetColumns().Logical()) {
				names.push_back(column.Name());
			}
		}
	}
	if (is_known && (relation.empty() || !with_outer)) {
		return true;
	}
	const Identifier alias("probe");
	auto probe = make_uniq<SelectNode>();
	probe->select_list.push_back(make_uniq<StarExpression>(relation));
	probe->from_table = select.from_table->Copy();
	is_known = !InferQueryTypes(*probe, names).empty();
	bool has_cte = std::any_of(cte_scopes.begin(), cte_scopes.end(),
	                           [](const CommonTableExpressionMap &scope) { return !scope.map.empty(); });
	for (idx_t i = with_outer && !has_cte ? table_scopes.size() : 0; i > 0 && !is_known; i--) {
		// e.g. the star of a table of an outer query
		for (auto &table : table_scopes[i - 1]) {
			if (table.get() && table.get() != select.from_table) {
				auto statement = make_uniq<SelectStatement>();
				statement->node = std::move(probe);
				auto join = make_uniq<JoinRef>(JoinRefType::CROSS);
				join->left = table.get()->Copy();
				join->right = make_uniq<SubqueryRef>(std::move(statement), alias);
				probe = make_uniq<SelectNode>();
				probe->select_list.push_back(make_uniq<StarExpression>(alias));
				probe->from_table = std::move(join);
			}
		}
		is_known = !InferQueryTypes(*probe, names).empty();
	}
	return is_known;
}

//! Whether a name is a function, unless a table, a subquery or a CTE has a column with the name
static bool PostgresIsValueFunction(const ColumnRefExpression &column_ref) {
	static const case_insensitive_set_t VALUE_FUNCTIONS = {"current_date", "current_timestamp", "localtimestamp"};
	return !column_ref.IsQualified() && VALUE_FUNCTIONS.count(column_ref.GetColumnName().GetIdentifierName()) > 0;
}

static bool PostgresIsAggregateCall(const ParsedExpression &expr) {
	return expr.GetExpressionClass() == ExpressionClass::FUNCTION &&
	       PostgresCapabilities::IsAggregateFunction(
	           expr.Cast<FunctionExpression>().FunctionName().GetIdentifierName());
}

//! Whether an expression reads a column outside of its subqueries
static bool PostgresHasColumn(const ParsedExpression &expr) {
	bool result = expr.GetExpressionClass() == ExpressionClass::COLUMN_REF &&
	              !PostgresIsValueFunction(expr.Cast<ColumnRefExpression>());
	ParsedExpressionIterator::EnumerateChildren(
	    expr, [&](const ParsedExpression &child) { result = result || PostgresHasColumn(child); });
	return result;
}

//! Removes the names of the tables in front of the columns of a written expression
static string PostgresRemoveTableNames(const string &sql) {
	string result;
	idx_t end = 0;
	for (idx_t start = 0; start < sql.size(); start = end) {
		end = start + 1;
		if (sql[start] == '"' || sql[start] == '\'') {
			auto quote = sql.find(sql[start], end);
			end = quote == string::npos ? sql.size() : quote + 1;
		}
		if (sql[start] == '"' && sql.compare(end, 2, ".\"") == 0) {
			end++;
		} else {
			result += sql.substr(start, end - start);
		}
	}
	return result;
}

//! Whether a written expression is only a column
static bool PostgresIsColumn(const string &sql) {
	return PostgresIsNameAlone(PostgresRemoveTableNames(sql));
}

//! Whether Postgres can compute an expression without its columns
static bool PostgresIsFoldable(const ParsedExpression &expr) {
	idx_t child_count = 0;
	idx_t foldable_count = 0;
	bool is_first_foldable = false;
	bool has_null = false;
	ParsedExpressionIterator::EnumerateChildren(expr, [&](const ParsedExpression &child) {
		bool is_foldable = PostgresIsFoldable(child);
		Value constant;
		has_null = has_null || (PostgresCapabilities::TryGetConstantValue(child, constant) && constant.IsNull());
		is_first_foldable = is_first_foldable || (child_count == 0 && is_foldable);
		foldable_count += is_foldable ? 1 : 0;
		child_count++;
	});
	switch (expr.GetExpressionClass()) {
	case ExpressionClass::COLUMN_REF:
		return PostgresIsValueFunction(expr.Cast<ColumnRefExpression>());
	case ExpressionClass::CONJUNCTION:
		return foldable_count > 0;
	case ExpressionClass::CASE:
		return is_first_foldable;
	default:
		if (expr.GetExpressionType() == ExpressionType::OPERATOR_COALESCE) {
			return is_first_foldable;
		}
		return has_null || foldable_count == child_count;
	}
}

//! Whether some grouping sets do not have a GROUP BY expression
static bool PostgresIsOptionalKey(const ParsedExpression &expr, const SelectNode &node) {
	idx_t count = 0;
	for (auto &grouping_set : node.groups.grouping_sets) {
		for (auto &index : grouping_set) {
			count += node.groups.group_expressions[index].get() == &expr ? 1 : 0;
		}
	}
	return count < node.groups.grouping_sets.size();
}

//! Whether an expression is a field of a column like (c).k
static bool PostgresIsColumnField(const ParsedExpression &expr) {
	if (expr.GetExpressionType() != ExpressionType::STRUCT_EXTRACT) {
		return false;
	}
	auto &value = *expr.Cast<OperatorExpression>().GetChildren()[0];
	return value.GetExpressionClass() == ExpressionClass::COLUMN_REF || PostgresIsColumnField(value);
}

static Identifier PostgresFieldName(const ParsedExpression &expr) {
	auto &field = expr.Cast<OperatorExpression>().GetChildren()[1]->Cast<ConstantExpression>();
	return Identifier(field.GetLiteral().ToValue().ToString());
}

void PostgresSQLWriter::RemoveTableNames(unique_ptr<ParsedExpression> &expr) {
	if (PostgresIsColumnField(*expr)) {
		// (c).k is the same key as c.k
		expr = make_uniq<ColumnRefExpression>(PostgresFieldName(*expr));
	} else if (expr->GetExpressionClass() == ExpressionClass::COLUMN_REF) {
		auto &column_ref = expr->Cast<ColumnRefExpression>();
		auto merged_column = writes_view ? FindMergedColumn(column_ref) : nullptr;
		if (merged_column && merged_column->GetExpressionClass() != ExpressionClass::COLUMN_REF) {
			expr = merged_column->Copy();
		} else {
			expr = make_uniq<ColumnRefExpression>(column_ref.GetColumnName());
		}
	}
	ParsedExpressionIterator::EnumerateChildren(*expr,
	                                            [&](unique_ptr<ParsedExpression> &child) { RemoveTableNames(child); });
}

vector<PostgresSQLWriter::GroupingKey> PostgresSQLWriter::GetGroupingKeys(const SelectNode &node) {
	vector<GroupingKey> result;
	idx_t condition_count = 0;
	for (auto &group : node.groups.group_expressions) {
		auto entry = FindGroupEntry(node, *group);
		auto &key = entry ? *entry : *group;
		if (!PostgresHasColumn(key) || key.HasSubquery()) {
			continue;
		}
		// Postgres can write two conditions alike (e.g. NOT (a = 1) and a <> 1)
		bool is_condition = InferType(key).id() == LogicalTypeId::BOOLEAN;
		condition_count += is_condition ? 1 : 0;
		bool is_column =
		    key.GetExpressionClass() == ExpressionClass::COLUMN_REF && PostgresIsColumn(WriteExpressionNode(key));
		GroupingKey grouping_key {key, key.Copy(), {}, is_column ? 0 : is_condition ? condition_count : 1};
		RemoveTableNames(grouping_key.expression);
		CollectQueryColumns(key, grouping_key.columns);
		result.push_back(std::move(grouping_key));
	}
	return result;
}

string PostgresSQLWriter::WriteGroupingKey(const ParsedExpression &expr, const SelectNode &node, bool as_expression) {
	auto verify_key = [&](const ParsedExpression &key) {
		bool is_subquery = node.groups.grouping_sets.size() > 1 && key.HasSubquery();
		if (is_subquery || (PostgresIsFoldable(key) && PostgresIsOptionalKey(expr, node))) {
			// Postgres can have another value in the grouping sets where it is NULL
			throw PostgresPushdownNotSupported("a constant or a subquery in GROUPING SETS");
		}
	};
	// a result can have a cast, without the cast the expression also groups its other uses (e.g. in the HAVING clause)
	auto is_expression = [&](const ParsedExpression &entry) {
		Value constant;
		return (as_expression || writes_view || !grouping_keys.empty()) &&
		       !PostgresCapabilities::TryGetConstantValue(entry, constant);
	};
	PostgresOrderedColumn column;
	bool is_position = PostgresTryGetOrderedPosition(expr, node.select_list, column);
	auto position_entry = is_position ? FindPosition(node, column.position.GetIndex()) : nullptr;
	if (position_entry) {
		verify_key(*position_entry);
		if (is_expression(*position_entry) && PostgresIsEntry(node.select_list, *position_entry)) {
			return WriteOrderingKey(*position_entry);
		}
	}
	if (!PostgresIsResultName(expr)) {
		if (!is_position) {
			verify_key(expr);
		}
		return WriteOrderingKey(expr);
	}
	auto &column_ref = expr.Cast<ColumnRefExpression>();
	auto &name = column_ref.GetColumnName();
	auto index = PostgresFindAlias(node.select_list, name);
	if (!index.IsValid()) {
		verify_key(expr);
		return WriteOrderingKey(expr);
	}
	// a name is a column of the FROM clause before it is an alias
	vector<Identifier> columns;
	bool is_known = GetStarNames(node, Identifier(), columns);
	bool is_column = PostgresCountName(columns, name) > 0;
	if (is_column && !column_ref.IsQualified()) {
		return WriteOrderingKey(expr);
	}
	if (!column_ref.IsQualified() && table_bindings.count(name.GetIdentifierName()) > 0) {
		vector<Identifier> row;
		if (GetStarNames(node, name, row) && !row.empty()) {
			// DuckDB groups by the row of a table before it looks for an alias
			throw PostgresPushdownNotSupported("the row " + name.GetIdentifierName());
		}
	}
	auto &entry = *node.select_list[index.GetIndex()];
	verify_key(entry);
	if (is_known && is_expression(entry)) {
		return WriteOrderingKey(entry);
	}
	auto read_type = column_read_types.find(name.GetIdentifierName());
	bool has_read_cast = read_type != column_read_types.end() && !read_type->second.empty();
	bool is_plain = is_known ? !is_column : !has_read_cast && !column_ref.IsQualified();
	if (is_plain && PostgresCountName(PostgresEntryNames(node.select_list), name) == 1) {
		return WriteIdentifier(entry.GetAlias());
	}
	if (!is_known || index.GetIndex() > PostgresFirstStar(node.select_list)) {
		throw PostgresPushdownNotSupported("GROUP BY of a name that several results have");
	}
	return to_string(index.GetIndex() + 1);
}

void PostgresSQLWriter::VerifySelectAliases(const SelectNode &node) {
	auto names = PostgresCapabilities::FindSelectAliasUsage(node, false);
	if (names.empty()) {
		return;
	}
	// as far as the columns are known
	vector<Identifier> columns;
	GetStarNames(node, Identifier(), columns);
	auto alias = std::find_if(names.begin(), names.end(),
	                          [&](const string &name) { return PostgresCountName(columns, Identifier(name)) == 0; });
	if (alias == names.end()) {
		return;
	}
	// a name in a subquery can be a column of its tables, then the query does not need the alias
	auto probe = unique_ptr_cast<QueryNode, SelectNode>(node.Copy());
	for (idx_t i = 0; i < probe->select_list.size(); i++) {
		auto &expr = *probe->select_list[i];
		if (expr.GetAlias().empty() || names.count(expr.GetAlias().GetIdentifierName()) == 0) {
			continue;
		}
		ColumnRefExpression reference(expr.GetAlias());
		for (auto &group : probe->groups.group_expressions) {
			if (group->Equals(reference) && PostgresCountName(columns, expr.GetAlias()) == 0) {
				// Postgres finds an alias in the GROUP BY clause as well
				group = ConstantExpression::Integer(NumericCast<int32_t>(i + 1));
			}
		}
		expr.ClearAlias();
	}
	for (auto &modifier : probe->modifiers) {
		if (modifier->type != ResultModifierType::ORDER_MODIFIER) {
			continue;
		}
		for (auto &order : modifier->Cast<OrderModifier>().orders) {
			if (order.expression->GetExpressionClass() == ExpressionClass::COLUMN_REF) {
				// a key that is only a name can be an alias in Postgres as well
				order.expression = ConstantExpression::Integer(1);
			}
		}
	}
	// the ORDER BY of a subquery is bound as well
	auto statement = make_uniq<SelectStatement>();
	statement->node = std::move(probe);
	auto query = PostgresCreateProbe(make_uniq<StarExpression>(), {}, make_uniq<SubqueryRef>(std::move(statement)));
	if (BindViewProbe(*query, table_scopes.size() - 1, false, columns).empty()) {
		throw PostgresPushdownNotSupported("the alias " + *alias + " in an expression");
	}
}

void PostgresSQLWriter::VerifyViewTable(const TableRef &ref) {
	if (ref.type != TableReferenceType::BASE_TABLE || !IsCTEReference(ref.Cast<BaseTableRef>())) {
		return;
	}
	auto &name = ref.Cast<BaseTableRef>().Table();
	for (idx_t i = cte_scopes.size(); i > 0; i--) {
		auto &scope = cte_scopes[i - 1].get();
		auto entry = scope.map.find(name);
		if (entry == scope.map.end()) {
			continue;
		}
		if (NumericCast<idx_t>(entry - scope.map.begin()) < cte_positions[&scope].visible_ctes) {
			return;
		}
		for (auto &cte : scope.map) {
			if (cte.second->query_node->type == QueryNodeType::RECURSIVE_CTE_NODE) {
				// Postgres finds all CTEs of a WITH RECURSIVE, DuckDB only those in front
				throw PostgresPushdownNotSupported("the CTE " + name.GetIdentifierName() +
				                                   " in front of its definition");
			}
		}
	}
}

static void PostgresCollectOuterColumns(QueryNode &node, vector<vector<Identifier>> &columns);

//! Collects the names of the columns in an expression that do not start with a table of one of its subqueries
static void PostgresCollectOuterColumns(ParsedExpression &expr, vector<vector<Identifier>> &columns) {
	if (expr.GetExpressionClass() == ExpressionClass::COLUMN_REF) {
		columns.push_back(expr.Cast<ColumnRefExpression>().ColumnNames());
	} else if (expr.GetExpressionClass() == ExpressionClass::SUBQUERY) {
		PostgresCollectOuterColumns(*expr.Cast<SubqueryExpression>().SubqueryMutable()->node, columns);
	}
	ParsedExpressionIterator::EnumerateChildren(
	    expr, [&](ParsedExpression &child) { PostgresCollectOuterColumns(child, columns); });
}

static void PostgresCollectOuterColumns(TableRef &ref, vector<vector<Identifier>> &columns) {
	if (ref.type == TableReferenceType::SUBQUERY) {
		PostgresCollectOuterColumns(*ref.Cast<SubqueryRef>().subquery->node, columns);
		return;
	}
	if (ref.type != TableReferenceType::JOIN) {
		ParsedExpressionIterator::EnumerateTableRefChildren(
		    ref, [&](unique_ptr<ParsedExpression> &child) { PostgresCollectOuterColumns(*child, columns); });
		return;
	}
	auto &join = ref.Cast<JoinRef>();
	PostgresCollectOuterColumns(*join.left, columns);
	// the right side sees the tables on its left, the condition those of both sides
	vector<vector<Identifier>> right_columns;
	PostgresCollectOuterColumns(*join.right, right_columns);
	vector<vector<Identifier>> condition_columns;
	if (join.condition) {
		PostgresCollectOuterColumns(*join.condition, condition_columns);
	}
	for (auto &names : right_columns) {
		if (!PostgresFindTable(*join.left, names[0])) {
			columns.push_back(names);
		}
	}
	for (auto &names : condition_columns) {
		if (!PostgresFindTable(*join.left, names[0]) && !PostgresFindTable(*join.right, names[0])) {
			columns.push_back(names);
		}
	}
}

static void PostgresCollectOuterColumns(QueryNode &node, vector<vector<Identifier>> &columns) {
	for (auto &cte : node.cte_map.map) {
		PostgresCollectOuterColumns(*cte.second->query_node, columns);
	}
	if (node.type == QueryNodeType::SET_OPERATION_NODE) {
		for (auto &child : node.Cast<SetOperationNode>().children) {
			PostgresCollectOuterColumns(*child, columns);
		}
	} else if (node.type == QueryNodeType::RECURSIVE_CTE_NODE) {
		PostgresCollectOuterColumns(*node.Cast<RecursiveCTENode>().left, columns);
		PostgresCollectOuterColumns(*node.Cast<RecursiveCTENode>().right, columns);
	} else if (node.type == QueryNodeType::SELECT_NODE) {
		auto &select = node.Cast<SelectNode>();
		PostgresCollectOuterColumns(*select.from_table, columns);
		vector<vector<Identifier>> select_columns;
		auto collect = [&](unique_ptr<ParsedExpression> &expr) {
			if (expr) {
				PostgresCollectOuterColumns(*expr, select_columns);
			}
		};
		for (auto expressions : {&select.select_list, &select.groups.group_expressions}) {
			for (auto &expr : *expressions) {
				collect(expr);
			}
		}
		collect(select.where_clause);
		collect(select.having);
		ParsedExpressionIterator::EnumerateQueryNodeModifiers(node, collect);
		for (auto &names : select_columns) {
			if (!PostgresFindTable(*select.from_table, names[0])) {
				columns.push_back(names);
			}
		}
	}
}

optional_ptr<const ParsedExpression> PostgresSQLWriter::FindPosition(const SelectNode &node, idx_t position) {
	for (auto &entry : node.select_list) {
		if (entry->GetExpressionClass() != ExpressionClass::STAR) {
			position--;
			if (position == 0) {
				return entry.get();
			}
			continue;
		}
		auto &columns = GetStarEntries(node, *entry);
		if (position <= columns.size()) {
			return columns[position - 1].expr.get();
		}
		position -= columns.size();
	}
	return nullptr;
}

optional_ptr<const ParsedExpression> PostgresSQLWriter::FindGroupEntry(const SelectNode &node,
                                                                       const ParsedExpression &group) {
	PostgresOrderedColumn column;
	if (PostgresTryGetOrderedPosition(group, node.select_list, column)) {
		return FindPosition(node, column.position.GetIndex());
	}
	if (!PostgresIsResultName(group)) {
		return nullptr;
	}
	auto &name = group.Cast<ColumnRefExpression>();
	auto index = PostgresFindAlias(node.select_list, name.GetColumnName());
	if (!index.IsValid()) {
		return nullptr;
	}
	if (!name.IsQualified()) {
		for (auto &column : GetColumns(table_scopes.back(), Identifier(), table_scopes.size() - 1)) {
			if (column.first == name.GetColumnName()) {
				// a name is a column of the FROM clause before it is an alias
				return nullptr;
			}
		}
	}
	return node.select_list[index.GetIndex()].get();
}

const PostgresSQLWriter::GroupedQuery &PostgresSQLWriter::GetGroupedQuery(const SelectNode &node) {
	auto entry = grouped_queries.find(&node);
	if (entry != grouped_queries.end()) {
		return entry->second;
	}
	GroupedQuery query(node);
	query.table_scope_count = table_scopes.size();
	for (auto &group : node.groups.group_expressions) {
		query.groups.push_back(*group);
		auto named_entry = FindGroupEntry(node, *group);
		if (named_entry) {
			query.groups.push_back(*named_entry);
		}
		auto &expr = query.groups.back().get();
		if (!PostgresHasColumn(expr) || expr.HasSubquery()) {
			continue;
		}
		GroupKey key {expr.Copy(), PostgresRemoveTableNames(WriteOrderingKey(expr)), {}, false, false, false};
		RemoveTableNames(key.expression);
		CollectQueryColumns(expr, key.columns);
		// a star does not cast its columns to the types they are read as
		bool is_star_column = named_entry && !PostgresIsEntry(node.select_list, *named_entry);
		key.is_column = key.columns[0].is_column && (is_star_column || PostgresIsNameAlone(key.sql));
		query.keys.push_back(std::move(key));
	}
	bool is_optional = node.groups.grouping_sets.size() > 1;
	for (auto &key : query.keys) {
		// a subquery reads the value of the rows in a column of another query and in a computed key
		key.finds_column = key.is_column && key.columns[0].table_scope_count == query.table_scope_count;
		key.is_computed =
		    !is_optional && std::all_of(key.columns.begin(), key.columns.end(),
		                                [&](const QueryColumn &column) { return IsReadable(query, column); });
	}
	return grouped_queries.emplace(&node, std::move(query)).first->second;
}

bool PostgresSQLWriter::IsGroup(const SelectNode &node, const ParsedExpression &expr) {
	auto &groups = GetGroupedQuery(node).groups;
	return std::any_of(groups.begin(), groups.end(), [&](const ParsedExpression &group) { return group.Equals(expr); });
}

bool PostgresSQLWriter::QueryColumn::operator==(const QueryColumn &other) const {
	return table_scope_count == other.table_scope_count && table == other.table && names == other.names;
}

bool PostgresSQLWriter::QueryColumn::Contains(const QueryColumn &other) const {
	// a column is no field of the row of its table
	auto column = other;
	column.names.resize(MinValue(names.size(), other.names.size()));
	return *this == column && (!names.empty() || other.names.empty());
}

bool PostgresSQLWriter::GroupKey::IsSame(const GroupKey &other) const {
	// a column of a subquery can have a cast in only one of them
	bool result = sql == other.sql || expression->Equals(*other.expression);
	for (idx_t i = 0; i < MinValue(columns.size(), other.columns.size()); i++) {
		auto &column = columns[i];
		auto &other_column = other.columns[i];
		// a merged column can be the one of each of its tables
		bool is_same_table = !column.table || !other_column.table || column.table == other_column.table;
		bool is_known = column.table_scope_count > 0;
		result = result && is_same_table && (!is_known || column.names == other_column.names);
	}
	return result;
}

//! The column that DuckDB finds for a name, a merged column comes before the others
static optional_idx PostgresFindColumn(const vector<PostgresStarColumn> &columns, const Identifier &name) {
	optional_idx result;
	for (idx_t i = 0; i < columns.size(); i++) {
		if (columns[i].expr.get().GetName() != name) {
			continue;
		}
		if (!columns[i].merged_columns.empty()) {
			return i;
		}
		result = i;
	}
	return result;
}

PostgresSQLWriter::QueryColumn PostgresSQLWriter::FindQueryColumn(const vector<Identifier> &names,
                                                                  idx_t table_scope_count) {
	for (idx_t i = table_scope_count; i > 0; i--) {
		auto &tables = table_scopes[i - 1];
		auto index = FindColumnName(tables, names, i - 1);
		if (!index.IsValid()) {
			continue;
		}
		QueryColumn result {i, nullptr, vector<Identifier>(names.begin() + index.GetIndex(), names.end()), true};
		if (index.GetIndex() > 0) {
			result.table =
			    FindSchemaTable(tables, index.GetIndex() > 1 ? names[0] : Identifier(), names[index.GetIndex() - 1], i);
			return result;
		}
		for (auto &table : tables) {
			auto &columns = GetStarColumns(*table.get(), i - 1);
			auto position = PostgresFindColumn(columns, names[0]);
			if (position.IsValid()) {
				result.table = columns[position.GetIndex()].table;
				result.is_column = columns[position.GetIndex()].is_column;
			}
		}
		return result;
	}
	return {0, nullptr, names, false};
}

void PostgresSQLWriter::CollectQueryColumns(const ParsedExpression &expr, vector<QueryColumn> &columns) {
	if (expr.GetExpressionClass() == ExpressionClass::COLUMN_REF) {
		columns.push_back(FindQueryColumn(expr.Cast<ColumnRefExpression>().ColumnNames(), table_scopes.size()));
	}
	ParsedExpressionIterator::EnumerateChildren(
	    expr, [&](const ParsedExpression &child) { CollectQueryColumns(child, columns); });
	if (PostgresIsColumnField(expr)) {
		columns.back().names.push_back(PostgresFieldName(expr));
	}
}

idx_t PostgresSQLWriter::GetTableScopeCount(const ParsedExpression &expr) {
	vector<vector<Identifier>> columns;
	PostgresCollectOuterColumns(*expr.Copy(), columns);
	idx_t result = 0;
	for (auto &names : columns) {
		result = MaxValue(result, FindQueryColumn(names, table_scopes.size()).table_scope_count);
	}
	return result;
}

optional_ptr<const PostgresSQLWriter::GroupKey> PostgresSQLWriter::FindKey(const GroupedQuery &query,
                                                                           const ParsedExpression &expr,
                                                                           const ParsedExpression &expression) {
	for (auto &key : query.keys) {
		if (!key.expression->Equals(expression)) {
			continue;
		}
		vector<QueryColumn> columns;
		CollectQueryColumns(expr, columns);
		if (columns == key.columns) {
			return &key;
		}
	}
	return nullptr;
}

bool PostgresSQLWriter::IsGroupedColumn(const GroupedQuery &query, const QueryColumn &column, bool is_written) {
	if (column.table_scope_count != query.table_scope_count) {
		return true;
	}
	for (auto &key : query.keys) {
		bool is_column =
		    is_written ? key.is_column : key.expression->GetExpressionClass() == ExpressionClass::COLUMN_REF;
		if (is_column && key.columns[0].Contains(column)) {
			return true;
		}
	}
	return false;
}

bool PostgresSQLWriter::HasGroupedPrimaryKey(const GroupedQuery &query, const TableRef &ref) {
	if (ref.type != TableReferenceType::BASE_TABLE || PostgresIsSemiJoinTable(*query.node.from_table, ref)) {
		return false;
	}
	auto &base = ref.Cast<BaseTableRef>();
	auto table = IsCTEReference(base, query.table_scope_count) ? nullptr : LookupTable(base);
	if (!table || !base.column_name_alias.empty()) {
		return false;
	}
	for (auto &constraint : table->GetConstraints()) {
		if (constraint->type != ConstraintType::UNIQUE || !constraint->Cast<UniqueConstraint>().IsPrimaryKey()) {
			continue;
		}
		auto &names = constraint->Cast<UniqueConstraint>().GetColumnNames();
		return std::all_of(names.begin(), names.end(), [&](const Identifier &name) {
			return std::any_of(query.keys.begin(), query.keys.end(), [&](const GroupKey &key) {
				return key.is_column && key.columns[0].table == ref &&
				       key.columns[0].names == vector<Identifier> {name};
			});
		});
	}
	return false;
}

bool PostgresSQLWriter::IsReadable(const GroupedQuery &query, const QueryColumn &column) {
	return IsGroupedColumn(query, column, true) || (column.table && HasGroupedPrimaryKey(query, *column.table));
}

optional_idx PostgresSQLWriter::FindColumnName(const vector<reference<const unique_ptr<TableRef>>> &tables,
                                               const vector<Identifier> &names, idx_t table_scope_count) {
	auto has_column = [&](const Identifier &table, idx_t index) {
		auto &columns = GetColumns(tables, table, table_scope_count);
		return std::any_of(columns.begin(), columns.end(), [&](const pair<Identifier, LogicalType> &column) {
			return column.first == names[index] &&
			       (index + 1 == names.size() || column.second.id() == LogicalTypeId::STRUCT);
		});
	};
	if (names.size() == 1 && has_column(Identifier(), 0)) {
		// a column comes before the row of a table
		return 0;
	}
	if (names.size() > 2 && FindSchemaTable(tables, names[0], names[1], table_scope_count + 1)) {
		return 2;
	}
	if (PostgresFindTable(tables, names[0]) && (names.size() == 1 || has_column(names[0], 1))) {
		return 1;
	}
	return has_column(Identifier(), 0) ? optional_idx(0) : optional_idx();
}

bool PostgresSQLWriter::HasReferencedColumn(const vector<reference<const unique_ptr<TableRef>>> &tables,
                                            const vector<Identifier> &names, idx_t table_scope_count) {
	return FindColumnName(tables, names, table_scope_count).IsValid();
}

void PostgresSQLWriter::VerifyLeftColumn(const Identifier &name) {
	bool has_several_tables = false;
	for (auto &left : left_tables) {
		has_several_tables = has_several_tables || left.tables.size() > 1;
	}
	for (idx_t i = has_several_tables ? table_scopes.size() : 0; i > 0; i--) {
		if (table_scopes[i - 1].empty()) {
			continue;
		}
		auto &columns = GetColumns(table_scopes[i - 1], Identifier(), i - 1);
		auto column = std::find_if(columns.begin(), columns.end(),
		                           [&](const pair<Identifier, LogicalType> &other) { return other.first == name; });
		if (column == columns.end()) {
			continue;
		}
		idx_t column_count = 0;
		for (auto &left : left_tables) {
			auto scope_count = left.table_scope_count;
			bool has_scope = i > scope_count && i <= scope_count + left.tables.size();
			for (idx_t table = 0; has_scope && table < left.tables.size(); table++) {
				for (auto &other : GetColumns({left.tables[table]}, Identifier(), scope_count + table)) {
					column_count += other.first.GetIdentifierName() == column->first.GetIdentifierName() ? 1 : 0;
				}
			}
		}
		if (column_count > 1) {
			// DuckDB takes the nearest table, Postgres looks at all tables on the left at once
			throw PostgresPushdownNotSupported("the column " + name.GetIdentifierName() +
			                                   " of several tables on the left of a join");
		}
		return;
	}
}

void PostgresSQLWriter::VerifyRow(const Identifier &name) {
	bool is_row = false;
	for (idx_t i = table_bindings.count(name.GetIdentifierName()) > 0 ? table_scopes.size() : 0; i > 0; i--) {
		auto index = FindColumnName(table_scopes[i - 1], {name}, i - 1);
		if (!index.IsValid()) {
			continue;
		}
		if (index.GetIndex() > 0) {
			is_row = true;
			continue;
		}
		if (is_row) {
			// Postgres looks for a column in all queries before it takes the row of a table
			throw PostgresPushdownNotSupported("the row " + name.GetIdentifierName());
		}
		return;
	}
}

void PostgresSQLWriter::VerifyJoinCondition(const JoinRef &join) {
	auto &left = left_tables.back();
	if (left.tables.empty()) {
		return;
	}
	vector<Identifier> result_names;
	auto probe = PostgresCreateProbe(join.condition->Copy(), {join.left, join.right}, nullptr);
	if (!BindViewProbe(*probe, table_scopes.size(), false, result_names).empty()) {
		// it has only columns of the join
		return;
	}
	vector<vector<Identifier>> columns;
	PostgresCollectOuterColumns(*join.condition->Copy(), columns);
	auto tables = std::move(table_scopes.back());
	table_scopes.pop_back();
	for (auto &names : columns) {
		if (!HasReferencedColumn({join.left, join.right}, names, table_scopes.size()) &&
		    HasReferencedColumn(left.tables, names, left.table_scope_count)) {
			// Postgres finds a table of another query with the name or none
			throw PostgresPushdownNotSupported("a join condition with a table on the left of the join");
		}
	}
	table_scopes.push_back(std::move(tables));
}

void PostgresSQLWriter::VerifyLateralColumns(TableRef &ref, bool lateral) {
	// a function is always LATERAL in Postgres
	bool is_lateral = lateral || ref.type == TableReferenceType::TABLE_FUNCTION;
	auto &left = left_tables.back();
	if (!is_lateral || left.tables.empty() || ref.type == TableReferenceType::BASE_TABLE) {
		return;
	}
	if (ref.type == TableReferenceType::JOIN) {
		auto type = ref.Cast<JoinRef>().type;
		if (type != JoinType::SEMI && type != JoinType::ANTI) {
			// its two sides are verified on their own
			return;
		}
	}
	vector<vector<Identifier>> columns;
	PostgresCollectOuterColumns(*ref.Copy(), columns);
	for (auto &names : columns) {
		if (PostgresFindTable(left.tables, names[0]) &&
		    !HasReferencedColumn(left.tables, names, left.table_scope_count)) {
			// Postgres does not look for the column in the outer queries
			auto &table = names[0].GetIdentifierName();
			throw PostgresPushdownNotSupported(table + "." + names[1].GetIdentifierName() +
			                                   " of an outer query beside another table " + table);
		}
	}
}

void PostgresSQLWriter::VerifyField(const vector<Identifier> &names) {
	bool has_table_name = table_bindings.count(names[0].GetIdentifierName()) > 0 ||
	                      (names.size() > 2 && table_bindings.count(names[1].GetIdentifierName()) > 0);
	for (idx_t i = has_composites && has_table_name ? table_scopes.size() : 0; i > 0; i--) {
		auto &tables = table_scopes[i - 1];
		if (PostgresFindTable(tables, names[0]) ||
		    (names.size() > 2 && FindSchemaTable(tables, names[0], names[1], i))) {
			return;
		}
		if (tables.empty()) {
			continue;
		}
		for (auto &column : GetColumns(tables, Identifier(), i - 1)) {
			if (column.first != names[0] || column.second.id() != LogicalTypeId::STRUCT) {
				continue;
			}
			for (auto &field : StructType::GetChildTypes(column.second)) {
				if (names.size() == 1 || field.first == names[1]) {
					throw PostgresPushdownNotSupported("the column " + names[0].GetIdentifierName() +
					                                   " with the name of a table");
				}
			}
		}
	}
}

void PostgresSQLWriter::VerifyViewColumn(const ColumnRefExpression &column_ref) {
	// every table in Postgres has these columns
	static const case_insensitive_set_t SYSTEM_COLUMNS = {"tableoid", "xmin", "cmin", "xmax", "cmax", "ctid"};
	auto &names = column_ref.ColumnNames();
	if (FindColumnTable(column_ref)) {
		return;
	}
	auto &name = names.back();
	bool is_unqualified = names.size() == 1;
	if (!is_unqualified) {
		VerifyField(names);
	}
	if (is_unqualified && PostgresCapabilities::IsUnsupportedValueFunction(name)) {
		vector<Identifier> columns;
		if (!select_node || !GetStarNames(*select_node, Identifier(), columns) ||
		    PostgresCountName(columns, name) == 0) {
			throw PostgresPushdownNotSupported(column_ref.ToString());
		}
	}
	bool is_value_function =
	    PostgresIsValueFunction(column_ref) && identifier_spelling.count(name.GetIdentifierName()) > 0;
	if (is_unqualified && (SYSTEM_COLUMNS.count(name.GetIdentifierName()) > 0 || is_value_function)) {
		throw PostgresPushdownNotSupported("the column name " + name.GetIdentifierName());
	}
	bool is_function = false;
	for (auto &function : view_table_functions) {
		if (function.second == name && function.first != name && (is_unqualified || function.first == names[0])) {
			// DuckDB also finds the column of a table function with an alias by the name of the function
			throw PostgresPushdownNotSupported("the name " + name.GetIdentifierName() + " of the column " +
			                                   function.first.GetIdentifierName());
		}
		is_function = is_function || function.first == name;
	}
	if (is_unqualified && table_bindings.count(name.GetIdentifierName()) > 0) {
		auto type = InferType(column_ref).id();
		if (type == LogicalTypeId::STRUCT || (type == LogicalTypeId::INVALID && !is_function)) {
			throw PostgresPushdownNotSupported("the row " + name.GetIdentifierName());
		}
	}
}

bool PostgresSQLWriter::IsGroupingColumn(const SelectNode &node, const ColumnRefExpression &name,
                                         const vector<Identifier> &columns) {
	if (name.IsQualified() || PostgresCountName(columns, name.GetColumnName()) == 0) {
		return false;
	}
	for (auto &group : node.groups.group_expressions) {
		auto entry = FindGroupEntry(node, *group);
		reference<const ParsedExpression> key(entry ? *entry : *group);
		if (key.get().GetExpressionClass() != ExpressionClass::COLUMN_REF) {
			continue;
		}
		auto &path = key.get().Cast<ColumnRefExpression>().ColumnNames();
		bool is_field = path.size() > 1 && table_bindings.count(path[path.size() - 2].GetIdentifierName()) == 0;
		if (path.back() != name.GetColumnName() || is_field) {
			continue;
		}
		if (path.size() > 1 && PostgresCapabilities::HasCoalescingJoin(node)) {
			// the join decides which table a merged column belongs to
			throw PostgresPushdownNotSupported("HAVING of a merged column");
		}
		return true;
	}
	return false;
}

bool PostgresSQLWriter::ReplaceHavingAliases(const SelectNode &node, unique_ptr<ParsedExpression> &expr,
                                             vector<Identifier> &columns) {
	if (PostgresIsAggregateCall(*expr)) {
		// an aggregate reads columns
		return false;
	}
	if (PostgresIsResultName(*expr)) {
		auto &name = expr->Cast<ColumnRefExpression>();
		auto index = PostgresFindAlias(node.select_list, name.GetColumnName());
		if (!index.IsValid()) {
			return false;
		}
		bool is_known = !columns.empty() || GetStarNames(node, Identifier(), columns);
		if (!is_known || (name.IsQualified() && table_bindings.count(name.ColumnNames()[0].GetIdentifierName()) > 0)) {
			throw PostgresPushdownNotSupported("HAVING of a name that cannot be resolved");
		}
		if (IsGroupingColumn(node, name, columns)) {
			return false;
		}
		expr = node.select_list[index.GetIndex()]->Copy();
		expr->ClearAlias();
		if (node.groups.grouping_sets.size() > 1) {
			// k > 1 is not the grouping key a > 1 when k is an alias of a
			expr = make_uniq<OperatorExpression>(ExpressionType::OPERATOR_COALESCE, std::move(expr));
		}
		return true;
	}
	bool result = false;
	ParsedExpressionIterator::EnumerateChildren(*expr, [&](unique_ptr<ParsedExpression> &child) {
		result = ReplaceHavingAliases(node, child, columns) || result;
	});
	return result;
}

void PostgresSQLWriter::VerifyHavingColumn(const GroupedQuery &query, const QueryColumn &column) {
	if (!IsGroupedColumn(query, column, false)) {
		// DuckDB takes the column of an outer query with the name
		throw PostgresPushdownNotSupported("HAVING of a column that is not grouped");
	}
}

void PostgresSQLWriter::VerifyHavingColumns(const SelectNode &node, const ParsedExpression &having) {
	auto &query = GetGroupedQuery(node);
	std::function<void(const ParsedExpression &)> verify = [&](const ParsedExpression &expr) {
		auto expression = expr.Copy();
		RemoveTableNames(expression);
		bool is_group = expr.HasSubquery() ? IsGroup(node, expr) : FindKey(query, expr, *expression) != nullptr;
		if (is_group || PostgresIsAggregateCall(expr)) {
			return;
		}
		if (expr.GetExpressionClass() == ExpressionClass::COLUMN_REF) {
			auto &names = expr.Cast<ColumnRefExpression>().ColumnNames();
			VerifyHavingColumn(query, FindQueryColumn(names, table_scopes.size()));
		}
		ParsedExpressionIterator::EnumerateChildren(expr, verify);
	};
	verify(having);
}

string PostgresSQLWriter::WriteHaving(const SelectNode &node, bool &has_alias) {
	auto having = node.having->Copy();
	vector<Identifier> columns;
	has_alias = ReplaceHavingAliases(node, having, columns);
	if (table_scopes.size() > 1) {
		VerifyHavingColumns(node, *having);
		is_having = true;
	}
	if (has_alias) {
		written_expressions.push_back(std::move(having));
	}
	auto result = WriteExpression(has_alias ? *written_expressions.back() : *node.having);
	is_having = false;
	return result;
}

//! The leftmost SELECT of a set operation, which determines the names and types of its result columns, "scopes" gets
//! the CTEs of the queries that it is in
static optional_ptr<const SelectNode>
PostgresLeftmostSelect(const QueryNode &node, vector<reference<const CommonTableExpressionMap>> &scopes) {
	scopes.push_back(node.cte_map);
	switch (node.type) {
	case QueryNodeType::SELECT_NODE:
		return &node.Cast<SelectNode>();
	case QueryNodeType::SET_OPERATION_NODE: {
		auto &setop = node.Cast<SetOperationNode>();
		return setop.children.empty() ? nullptr : PostgresLeftmostSelect(*setop.children[0], scopes);
	}
	case QueryNodeType::RECURSIVE_CTE_NODE:
		return PostgresLeftmostSelect(*node.Cast<RecursiveCTENode>().left, scopes);
	default:
		return nullptr;
	}
}

//! Whether a FROM clause has a table or subquery with a name
static bool PostgresHasTable(const TableRef &ref, const Identifier &name) {
	if (ref.type == TableReferenceType::JOIN && ref.alias.empty()) {
		auto &join = ref.Cast<JoinRef>();
		return PostgresHasTable(*join.left, name) || PostgresHasTable(*join.right, name);
	}
	bool is_table = ref.type == TableReferenceType::BASE_TABLE && ref.alias.empty();
	return (is_table ? ref.Cast<BaseTableRef>().Table() : ref.alias) == name;
}

static optional_ptr<const SelectNode> PostgresLeftmostSelect(const QueryNode &node) {
	vector<reference<const CommonTableExpressionMap>> scopes;
	return PostgresLeftmostSelect(node, scopes);
}

vector<reference<const ParsedExpression>>
PostgresSQLWriter::FindResultColumns(const SelectNode &select, const ColumnRefExpression &name, bool &is_ambiguous) {
	vector<reference<const ParsedExpression>> result;
	auto &from = *select.from_table;
	auto has_column = [&](const Identifier &column) {
		if (from.type == TableReferenceType::EMPTY_FROM) {
			return false;
		}
		vector<Identifier> columns;
		// a CTE of the query can have the name of one that another CTE reads, a view resolves them
		if ((!writes_view && !cte_scopes.empty()) || !GetStarNames(select, Identifier(), columns, true)) {
			throw PostgresPushdownNotSupported("ORDER BY name that cannot be resolved");
		}
		return PostgresCountName(columns, column) > 0;
	};
	bool has_star = false;
	bool has_outer = false;
	for (auto &entry : select.select_list) {
		if (entry->GetExpressionClass() == ExpressionClass::STAR) {
			auto &relation = entry->Cast<StarExpression>().RelationName();
			if (relation.empty() && !name.IsQualified()) {
				// the columns of a star without a table are the ones of the FROM clause
				has_star = true;
				continue;
			}
			bool is_outer = !relation.empty() && !PostgresHasTable(from, relation);
			vector<Identifier> names;
			// the star of a column with fields has the name of a table for Postgres if there is one
			if ((is_outer && has_column(relation)) || !GetStarNames(select, relation, names, is_outer)) {
				if (name.IsQualified() || is_outer) {
					throw PostgresPushdownNotSupported("ORDER BY name that cannot be resolved");
				}
				has_star = true;
				continue;
			}
			for (auto &column : names) {
				if (column == name.GetColumnName()) {
					auto path = relation.empty() ? vector<Identifier> {column} : vector<Identifier> {relation, column};
					written_expressions.push_back(make_uniq<ColumnRefExpression>(path));
					result.push_back(*written_expressions.back());
					has_outer = has_outer || is_outer;
				}
			}
		} else if (entry->GetExpressionClass() == ExpressionClass::COLUMN_REF &&
		           entry->GetName() == name.GetColumnName()) {
			auto &names = entry->Cast<ColumnRefExpression>().ColumnNames();
			// the names in front of a column are its table and the schema of the table
			idx_t column_index = 0;
			for (idx_t i = 0; i < 2 && i + 1 < names.size() && column_index == 0; i++) {
				if (table_bindings.count(names[i].GetIdentifierName()) > 0) {
					column_index = i + 1;
				}
			}
			bool is_outer = column_index > 0 ? !PostgresHasTable(from, names[column_index - 1])
			                                 : names.size() > 1 && table_scopes.size() > 1 && !has_column(names[0]);
			if (column_index + 1 < names.size() && !is_outer) {
				// the field of a column of the FROM clause is no result with its name
				is_ambiguous = true;
			} else {
				result.push_back(*entry);
				has_outer = has_outer || is_outer;
			}
		}
	}
	if (!writes_view && has_outer && ambiguous_identifiers.count(name.GetColumnName().GetIdentifierName()) > 0) {
		throw PostgresPushdownNotSupported("ORDER BY name that cannot be resolved");
	}
	if (has_outer && (has_star || result.size() > 1) && has_column(name.GetColumnName())) {
		// Postgres takes the name alone for results that are the same column, DuckDB for the one of the FROM clause
		is_ambiguous = true;
		if (has_star) {
			result.push_back(name);
		}
	}
	return result;
}

vector<Identifier> PostgresSQLWriter::GetResultNames(const QueryNode &node, vector<idx_t> &positions) {
	vector<reference<const CommonTableExpressionMap>> scopes;
	auto &select = *PostgresLeftmostSelect(node, scopes);
	vector<Identifier> result;
	for (auto &scope : scopes) {
		cte_scopes.push_back(scope);
		// the query that is being written has its position
		cte_positions.insert({&scope.get(), {table_scopes.size(), scope.get().map.size()}});
	}
	for (auto &entry : select.select_list) {
		positions.push_back(result.size() + 1);
		if (entry->GetExpressionClass() != ExpressionClass::STAR) {
			result.push_back(entry->GetName());
			continue;
		}
		auto &relation = entry->Cast<StarExpression>().RelationName();
		bool is_outer = !relation.empty() && !PostgresHasTable(*select.from_table, relation);
		vector<Identifier> names;
		if (!GetStarNames(select, relation, names, is_outer)) {
			result.clear();
			break;
		}
		result.insert(result.end(), names.begin(), names.end());
	}
	cte_scopes.erase(cte_scopes.end() - NumericCast<int64_t>(scopes.size()), cte_scopes.end());
	return result;
}

//! Whether a column can be one of a star, the * of a join can have merged columns instead of the ones of its tables
static bool PostgresIsStarColumn(const SelectNode &select, const ColumnRefExpression &column) {
	auto &path = column.ColumnNames();
	bool is_name = PostgresIsResultName(column);
	auto &from = *select.from_table;
	auto table = from.alias.empty() && from.type == TableReferenceType::BASE_TABLE ? from.Cast<BaseTableRef>().Table()
	                                                                               : from.alias;
	auto &select_list = select.select_list;
	return std::any_of(select_list.begin(), select_list.end(), [&](const unique_ptr<ParsedExpression> &expr) {
		if (expr->GetExpressionClass() != ExpressionClass::STAR) {
			return false;
		}
		auto &relation = expr->Cast<StarExpression>().RelationName();
		return is_name || (path.size() == 2 && path[0] == (relation.empty() ? table : relation));
	});
}

bool PostgresSQLWriter::TryFindResult(const QueryNode &node, const ParsedExpression &key,
                                      PostgresOrderedColumn &column) {
	auto &select = *PostgresLeftmostSelect(node);
	auto &select_list = select.select_list;
	if (PostgresTryGetOrderedPosition(key, select_list, column)) {
		return true;
	}
	bool is_select = node.type == QueryNodeType::SELECT_NODE;
	optional_idx index;
	if (is_select && PostgresIsResultName(key)) {
		auto &name = key.Cast<ColumnRefExpression>();
		index = PostgresFindAlias(select_list, name.GetColumnName());
		if (!index.IsValid()) {
			bool has_field = false;
			auto columns = FindResultColumns(select, name, has_field);
			if (has_field || columns.size() > 1) {
				return false;
			}
			for (idx_t i = 0; i < select_list.size(); i++) {
				// the column can have another name as a result
				bool is_result =
				    columns.empty() ? select_list[i]->Equals(key) : select_list[i].get() == &columns[0].get();
				if (is_result) {
					index = i;
				}
			}
		}
	} else if (is_select) {
		for (idx_t i = 0; i < select_list.size() && !index.IsValid(); i++) {
			if (select_list[i]->Equals(key)) {
				index = i;
			}
		}
	}
	vector<idx_t> positions;
	auto names = GetResultNames(node, positions);
	if (index.IsValid()) {
		column.entry = select_list[index.GetIndex()].get();
		if (index.GetIndex() < positions.size()) {
			column.position = positions[index.GetIndex()];
		}
	} else if (key.GetExpressionClass() == ExpressionClass::COLUMN_REF) {
		// a column of a star, or the first result of a set operation with the name
		auto &name = key.Cast<ColumnRefExpression>();
		auto result = std::find(names.begin(), names.end(), name.GetColumnName());
		bool is_result =
		    !is_select || (PostgresIsStarColumn(select, name) && PostgresCountName(names, name.GetColumnName()) == 1);
		if (result != names.end() && is_result) {
			column.position = NumericCast<idx_t>(result - names.begin()) + 1;
		}
	}
	return column.position.IsValid();
}

//! Whether a modifier is a DISTINCT without ON, an ORDER BY can only refer to the results then
static bool PostgresIsDistinct(const ResultModifier &modifier) {
	return modifier.type == ResultModifierType::DISTINCT_MODIFIER &&
	       modifier.Cast<DistinctModifier>().distinct_on_targets.empty();
}

vector<vector<string>> PostgresSQLWriter::WriteOrderKeys(const vector<reference<const ParsedExpression>> &exprs,
                                                         optional_ptr<const QueryNode> node) {
	optional_ptr<const SelectNode> leftmost;
	optional_ptr<const vector<unique_ptr<ParsedExpression>>> select_list;
	bool is_select = node && node->type == QueryNodeType::SELECT_NODE;
	bool has_distinct = false;
	bool has_order = false;
	if (node) {
		leftmost = PostgresLeftmostSelect(*node);
		if (leftmost) {
			select_list = &leftmost->select_list;
		}
		for (auto &modifier : node->modifiers) {
			has_order = has_order || modifier->type == ResultModifierType::ORDER_MODIFIER;
			has_distinct = has_distinct || PostgresIsDistinct(*modifier);
		}
	}
	bool has_star = select_list && PostgresFirstStar(*select_list) < select_list->size();
	// binding the whole query also expands its stars and determines the types of aggregates and GROUPING() entries
	bool is_bound = false;
	vector<Identifier> bound_names;
	vector<LogicalType> bound_types;
	auto bind_results = [&]() {
		if (!is_bound) {
			is_bound = true;
			bound_types = InferQueryTypes(*node, bound_names);
		}
	};
	auto column_type = [&](const PostgresOrderedColumn &column) {
		if (column.position.IsValid()) {
			bind_results();
			if (column.position.GetIndex() <= bound_types.size()) {
				return bound_types[column.position.GetIndex() - 1];
			}
		}
		// the query cannot be bound on its own (e.g. a correlated column reference), or a star precedes the entry
		return column.entry && is_select ? InferType(*column.entry) : LogicalType(LogicalType::INVALID);
	};
	// the names of the result columns, none if the ones of a star are not known
	vector<Identifier> result_names;
	// the position of the first column of each entry, as far as it is known
	vector<idx_t> entry_positions;
	auto get_names = [&]() -> const vector<Identifier> & {
		if (entry_positions.empty()) {
			result_names = GetResultNames(*node, entry_positions);
		}
		return result_names;
	};
	// a name alone can be a result, in a cast it is a column of the FROM clause
	auto write_cast = [&](const string &key, const LogicalType &type) -> string {
		if (has_distinct) {
			throw PostgresPushdownNotSupported("ORDER BY of a name that several results have");
		}
		return WriteOrderedOperand("CAST(" + key + " AS " + WriteType(type) + ")", type);
	};
	auto write_expression = [&](const ParsedExpression &expr) -> string {
		auto key = WriteOrderingKey(expr);
		if (node && PostgresIsNameAlone(key) && key != WriteIdentifier(expr.GetName())) {
			// e.g. a cast to the type of its column is not written
			return write_cast(key, InferType(expr));
		}
		if (catalog.HasBinaryCollation()) {
			return key;
		}
		if (node && !is_select) {
			throw PostgresPushdownNotSupported("unsupported ORDER BY of a set operation");
		}
		auto type = InferType(expr);
		if (has_distinct && PostgresGetStringOrdering(type) != PostgresStringOrdering::NONE) {
			// with DISTINCT the ORDER BY expressions must appear in the select list, a pinned collation changes them
			throw PostgresPushdownNotSupported("the string ordering of the database differs from DuckDB's");
		}
		return WriteOrderedOperand(key, type);
	};
	// the key of a name that is no alias, the only column of the select list with the name or else one of the FROM
	// clause
	auto write_source = [&](const ColumnRefExpression &expr) -> string {
		// Postgres takes a name alone for a result, also for a field of a struct or for one of the columns that a join
		// merges
		bool is_ambiguous = false;
		auto columns = FindResultColumns(*leftmost, expr, is_ambiguous);
		auto &column = columns.size() == 1 ? columns[0].get() : expr;
		if (columns.size() > 1 && PostgresCapabilities::HasCoalescingJoin(*leftmost)) {
			is_ambiguous = true;
			for (auto &entry : columns) {
				if (entry.get().Equals(expr)) {
					// for DuckDB the merged column of a FULL JOIN is no column of the select list
					throw PostgresPushdownNotSupported("ORDER BY of a name that several results have");
				}
			}
		}
		return is_ambiguous ? write_cast(WriteOrderingKey(column), InferType(column)) : write_expression(column);
	};
	// a result column is ordered by its position / alias ("key") - unless the collation has to be pinned, which
	// requires ordering by the expression producing it
	auto write_column = [&](const string &key, const PostgresOrderedColumn &column) -> string {
		if (catalog.HasBinaryCollation() && column.entry) {
			return key;
		}
		auto type = column_type(column);
		if (!column.entry && type.id() == LogicalTypeId::INVALID) {
			if (catalog.HasBinaryCollation() && bound_types.empty()) {
				// the query cannot be bound on its own (e.g. a correlated subquery) - its type does not matter when the
				// database orders strings like DuckDB, so the position is kept
				return key;
			}
			// out of range, or the type of the column a star expands to cannot be determined - DuckDB decides
			throw PostgresPushdownNotSupported("ORDER BY position that cannot be resolved");
		}
		if (!writes_view && !column.entry && type.id() == LogicalTypeId::VARCHAR) {
			auto &name = bound_names[column.position.GetIndex() - 1];
			auto read_type = column_read_types.find(name.GetIdentifierName());
			if (read_type != column_read_types.end() && (read_type->second == "TEXT" || read_type->second == "?")) {
				// a star does not cast its columns to the types they are read as
				bool is_star_column = PostgresCountName(bound_names, name) == 1 &&
				                      PostgresCountName(PostgresEntryNames(*select_list), name) == 0;
				if (!is_select || has_distinct || !is_star_column) {
					throw PostgresPushdownNotSupported("ORDER BY position of a column that is read as text");
				}
				written_expressions.push_back(make_uniq<ColumnRefExpression>(name));
				return write_source(written_expressions.back()->Cast<ColumnRefExpression>());
			}
		}
		if (catalog.HasBinaryCollation() || PostgresGetStringOrdering(type) == PostgresStringOrdering::NONE) {
			return key;
		}
		if (!is_select || has_distinct || !column.entry) {
			if (!has_order) {
				// a DISTINCT ON compares its targets only for equality
				return key;
			}
			// a set operation can only be ordered by its result columns, with DISTINCT the ORDER BY expressions must
			// appear in the select list, and a column a star expands to has no expression - none can pin the collation
			throw PostgresPushdownNotSupported("the string ordering of the database differs from DuckDB's");
		}
		return WriteOrderedOperand(WriteExpression(*column.entry), type);
	};
	// Postgres finds a result only by a name alone, a name in an expression (e.g. a cast) is a column of the FROM
	// clause
	auto write_name = [&](const ColumnRefExpression &expr) -> string {
		auto &name = expr.GetColumnName();
		auto alias = PostgresFindAlias(*select_list, name);
		if (is_select && !alias.IsValid()) {
			return write_source(expr);
		}
		auto &names = get_names();
		PostgresOrderedColumn column;
		if (is_select) {
			column.entry = (*select_list)[alias.GetIndex()].get();
			if (alias.GetIndex() < entry_positions.size()) {
				column.position = entry_positions[alias.GetIndex()];
			}
		} else {
			// the first result with the name
			auto entry = std::find(names.begin(), names.end(), name);
			if (entry != names.end()) {
				column.position = NumericCast<idx_t>(entry - names.begin()) + 1;
				if (!has_star) {
					column.entry = (*select_list)[column.position.GetIndex() - 1].get();
				}
			}
		}
		if (!column.position.IsValid()) {
			// behind a star with columns that are not known, or the name is one of another branch of a set operation
			throw PostgresPushdownNotSupported("ORDER BY name that cannot be resolved");
		}
		auto position = column.position.GetIndex();
		bool is_unique = PostgresCountName(names, name) == 1;
		return write_column(is_unique ? WriteIdentifier(names[position - 1]) : to_string(position), column);
	};
	vector<vector<string>> result;
	for (auto &key_expr : exprs) {
		auto &expr = key_expr.get();
		vector<string> keys;
		PostgresOrderedColumn column;
		if (expr.GetExpressionClass() == ExpressionClass::STAR) {
			// ORDER BY ALL - order by all select-list positions
			if (!select_list || !is_select || has_star) {
				throw PostgresPushdownNotSupported("ORDER BY ALL without a star-free select list");
			}
			for (idx_t i = 0; i < select_list->size(); i++) {
				keys.push_back(write_column(to_string(i + 1), PostgresOrderedColumn {(*select_list)[i].get(), i + 1}));
			}
		} else if (select_list && PostgresTryGetOrderedPosition(expr, *select_list, column)) {
			keys.push_back(write_column(WriteOrderingKey(expr), column));
		} else if (writes_view && select_list &&
		           (has_distinct || expr.GetExpressionClass() != ExpressionClass::COLUMN_REF) &&
		           TryFindResult(*node, expr, column)) {
			// the result has a cast that its expression has not, or the column has one that it has not in a star
			keys.push_back(write_column(to_string(column.position.GetIndex()), column));
		} else if (select_list && PostgresIsResultName(expr)) {
			keys.push_back(write_name(expr.Cast<ColumnRefExpression>()));
		} else {
			keys.push_back(write_expression(expr));
		}
		result.push_back(std::move(keys));
	}
	return result;
}

//! A column of the query in PostgresWriteResults, a result can have the name of the column
static string PostgresResultColumn(idx_t index) {
	return "view_query.c" + to_string(index);
}

//! Write a query around a query, with an expression over the columns of PostgresResultColumn for each of its results
static string PostgresWriteResults(const string &query_str, const vector<string> &expressions,
                                   const vector<string> &names) {
	string select_list;
	string columns;
	for (idx_t i = 0; i < names.size(); i++) {
		select_list += (i > 0 ? ", " : "") + expressions[i] + " AS " + names[i];
		columns += (i > 0 ? ", c" : "c") + to_string(i);
	}
	return "SELECT " + select_list + " FROM (" + query_str + ") AS view_query(" + columns + ")";
}

vector<string> PostgresSQLWriter::WriteResultNames(const vector<Identifier> &names) {
	vector<string> result;
	for (idx_t i = 0; i < names.size(); i++) {
		result.push_back(WriteIdentifier(PostgresColumnAlias(names[i].GetIdentifierName(), i)));
	}
	return result;
}

string PostgresSQLWriter::WriteOrderDirection(const OrderByNode &order) {
	auto &config = DBConfig::GetConfig(context);
	auto order_type = config.ResolveOrder(context, order.type);
	auto null_order = config.ResolveNullOrder(context, order_type, order.null_order);
	// Postgres sorts NULLs as larger than any value, DuckDB sorts them last by default
	return string(order_type == OrderType::DESCENDING ? " DESC" : " ASC") +
	       (null_order == OrderByNullType::NULLS_FIRST ? " NULLS FIRST" : " NULLS LAST");
}

string PostgresSQLWriter::WriteOrderList(const vector<OrderByNode> &orders, optional_ptr<const QueryNode> node) {
	vector<reference<const ParsedExpression>> exprs;
	for (auto &order : orders) {
		exprs.push_back(*order.expression);
	}
	auto order_keys = WriteOrderKeys(exprs, node);
	string result;
	for (idx_t i = 0; i < orders.size(); i++) {
		for (auto &key : order_keys[i]) {
			result += (result.empty() ? "" : ", ") + key + WriteOrderDirection(orders[i]);
		}
	}
	return result;
}

bool PostgresSQLWriter::TryWriteOrderedResults(const QueryNode &node, string &result) {
	auto leftmost = PostgresLeftmostSelect(node);
	if (!writes_view || catalog.HasBinaryCollation() || !leftmost) {
		return false;
	}
	bool only_results = node.type != QueryNodeType::SELECT_NODE;
	optional_ptr<const OrderModifier> order_modifier;
	for (auto &modifier : node.modifiers) {
		if (modifier->type == ResultModifierType::ORDER_MODIFIER) {
			order_modifier = modifier->Cast<OrderModifier>();
		}
		only_results = only_results || PostgresIsDistinct(*modifier);
	}
	if (!order_modifier || !only_results) {
		return false;
	}
	vector<Identifier> names;
	auto types = InferQueryTypes(node, names);
	if (names.empty()) {
		return false;
	}
	vector<string> columns;
	for (idx_t i = 0; i < names.size(); i++) {
		columns.push_back(PostgresResultColumn(i));
	}
	bool pins_collation = false;
	string order_list;
	for (auto &order : order_modifier->orders) {
		PostgresOrderedColumn column;
		idx_t first = 0;
		idx_t last = names.size() - 1;
		if (order.expression->GetExpressionClass() != ExpressionClass::STAR) {
			if (!TryFindResult(node, *order.expression, column) || column.position.GetIndex() > names.size()) {
				return false;
			}
			first = column.position.GetIndex() - 1;
			last = first;
		}
		for (idx_t i = first; i <= last; i++) {
			auto key = WriteOrderedOperand(columns[i], types[i]);
			pins_collation = pins_collation || key != columns[i];
			order_list += (order_list.empty() ? "" : ", ") + key + WriteOrderDirection(order);
		}
	}
	if (!pins_collation) {
		return false;
	}
	// the LIMIT follows the ORDER BY
	auto query = node.Copy();
	unique_ptr<QueryNode> limit = make_uniq<SelectNode>();
	query->modifiers.clear();
	for (auto &modifier : node.modifiers) {
		if (modifier->type != ResultModifierType::ORDER_MODIFIER) {
			(PostgresIsDistinct(*modifier) ? query : limit)->modifiers.push_back(modifier->Copy());
		}
	}
	if (result_nodes.count(&node) > 0) {
		result_nodes.insert(query.get());
	}
	result = PostgresWriteResults(WriteQueryNode(*query), columns, WriteResultNames(names)) + " ORDER BY " +
	         order_list + WriteResultModifiers(*limit);
	expanded_nodes.push_back(std::move(query));
	expanded_nodes.push_back(std::move(limit));
	return true;
}

string PostgresSQLWriter::WriteResultModifiers(const QueryNode &node,
                                               optional_ptr<const vector<unique_ptr<ParsedExpression>>> select_list) {
	string result;
	for (auto &modifier : node.modifiers) {
		switch (modifier->type) {
		case ResultModifierType::ORDER_MODIFIER: {
			auto &order_modifier = modifier->Cast<OrderModifier>();
			result += " ORDER BY " + WriteOrderList(order_modifier.orders, &node);
			break;
		}
		case ResultModifierType::LIMIT_MODIFIER: {
			auto &limit_modifier = modifier->Cast<LimitModifier>();
			if (limit_modifier.limit) {
				result += " LIMIT " + WriteExpression(*limit_modifier.limit);
			}
			if (limit_modifier.offset) {
				result += " OFFSET " + WriteExpression(*limit_modifier.offset);
			}
			break;
		}
		case ResultModifierType::DISTINCT_MODIFIER:
			// handled in WriteSelectNode
			break;
		default:
			throw InternalException("PostgresSQLWriter: unsupported result modifier - should have been blocked by "
			                        "SupportsPushdown");
		}
	}
	return result;
}

//===--------------------------------------------------------------------===//
// DML
//===--------------------------------------------------------------------===//
//! Postgres truncates identifiers to 63 bytes - longer names are made unique instead
static string PostgresColumnAlias(const string &name, idx_t index) {
	static constexpr idx_t MAX_IDENTIFIER_LENGTH = 63;
	if (name.size() <= MAX_IDENTIFIER_LENGTH) {
		return name;
	}
	auto suffix = "_" + to_string(index);
	idx_t length = MAX_IDENTIFIER_LENGTH - suffix.size();
	// do not cut a UTF-8 sequence in half
	while (length > 0 && (static_cast<uint8_t>(name[length]) & 0xC0) == 0x80) {
		length--;
	}
	return name.substr(0, length) + suffix;
}

//! The Postgres type of a column, if DuckDB reads it with a type that does not correspond to its Postgres type
//! (e.g. JSON columns read as VARCHAR, enums, composite types) - values assigned to these columns must be
//! converted to the Postgres type. Returns an empty string for regular columns.
static string PostgresNativeColumnType(TableCatalogEntry &table, const ColumnDefinition &column, bool &known) {
	auto &pg_table = table.Cast<PostgresTableEntry>();
	auto index = column.Logical().index;
	known = index < pg_table.postgres_type_names.size();
	string type_name = known ? pg_table.postgres_type_names[index] : string();
	bool requires_native = false;
	if (index < pg_table.postgres_types.size()) {
		auto info = pg_table.postgres_types[index].info;
		requires_native = info != PostgresTypeAnnotation::STANDARD && info != PostgresTypeAnnotation::FIXED_LENGTH_CHAR;
	}
	if (column.Type().id() == LogicalTypeId::VARCHAR && known) {
		static const case_insensitive_set_t TEXT_TYPES = {"\"pg_catalog\".\"text\"",
		                                                  "\"pg_catalog\".\"varchar\"",
		                                                  "\"pg_catalog\".\"bpchar\"",
		                                                  "\"pg_catalog\".\"name\"",
		                                                  "\"text\"",
		                                                  "\"varchar\"",
		                                                  "\"bpchar\""};
		requires_native = requires_native || TEXT_TYPES.count(type_name) == 0;
	}
	requires_native =
	    requires_native || TypeVisitor::Contains(column.Type(), [](const LogicalType &type) {
		    return type.HasAlias() || type.id() == LogicalTypeId::ENUM || type.id() == LogicalTypeId::STRUCT;
	    });
	if (!requires_native) {
		return string();
	}
	if (!known || type_name.empty()) {
		// the Postgres type is not known
		known = false;
		return "?";
	}
	return type_name;
}

string PostgresSQLWriter::WriteAssignment(const ParsedExpression &expr, TableCatalogEntry &table,
                                          const ColumnDefinition &column,
                                          optional_ptr<const LogicalType> source_type_override) {
	if (expr.GetExpressionClass() == ExpressionClass::DEFAULT) {
		return "DEFAULT";
	}
	auto &target_type = column.Type();
	Value value;
	if (PostgresCapabilities::TryGetConstantValue(expr, value) && value.IsNull()) {
		// NULL is converted to the column type
		return "NULL";
	}
	auto expr_str = WriteExpression(expr);
	if (PostgresCapabilities::TryGetConstantValue(expr, value)) {
		bool known;
		if (value.IsNull() || !PostgresNativeColumnType(table, column, known).empty()) {
			// untyped literals are converted to the column type by Postgres - verify that DuckDB can convert
			// the value as well (e.g. that it is a valid enum value)
			if (!value.IsNull() && !value.TryCastAs(context, target_type)) {
				throw PostgresPushdownNotSupported("invalid value for a column of type " + target_type.ToString());
			}
			if (value.IsNull() || value.type().id() == LogicalTypeId::VARCHAR) {
				return expr_str;
			}
		} else {
			// cast constants locally - with DuckDB's cast semantics
			auto cast_result = value.TryCastAs(context, target_type);
			if (cast_result && PostgresCapabilities::SupportsValue(*cast_result)) {
				return WriteConstant(*cast_result);
			}
		}
	}
	auto source_type = source_type_override ? *source_type_override : InferType(expr);
	if (source_type.id() == LogicalTypeId::INVALID) {
		throw PostgresPushdownNotSupported("cannot determine the type of an assigned value");
	}
	return WriteAssignmentCast(expr_str, source_type, table, column);
}

string PostgresSQLWriter::WriteAssignmentCast(const string &expr_str, const LogicalType &source_type,
                                              TableCatalogEntry &table, const ColumnDefinition &column) {
	auto &target_type = column.Type();
	bool known;
	auto native_type = PostgresNativeColumnType(table, column, known);
	if (!native_type.empty()) {
		if (source_type == target_type && (target_type.id() != LogicalTypeId::VARCHAR || source_type.HasAlias())) {
			// e.g. an enum value of the same type, or excluded.<column>
			if (PostgresColumnReadType(table, column) == "DOUBLE PRECISION") {
				// Postgres casts a DOUBLE PRECISION to a NUMERIC with 15 digits, its text has all digits
				return "CAST(CAST(" + expr_str + " AS TEXT) AS NUMERIC)";
			}
			return expr_str;
		}
		if (!known || (target_type.id() != LogicalTypeId::VARCHAR && target_type.id() != LogicalTypeId::ENUM)) {
			throw PostgresPushdownNotSupported("unsupported assignment to a column of type " + target_type.ToString());
		}
		static const case_insensitive_set_t JSON_TYPES = {"\"pg_catalog\".\"json\"", "\"pg_catalog\".\"jsonb\"",
		                                                  "\"json\"", "\"jsonb\""};
		if (source_type.id() == LogicalTypeId::DECIMAL && JSON_TYPES.count(native_type) > 0) {
			// a number in JSON has a digit before the point
			return "CAST(CAST(" + WriteResultCast(expr_str, source_type) + " AS TEXT) AS " + native_type + ")";
		}
		// DuckDB converts the value to a string (or enum value) - Postgres parses the text representation
		auto text = source_type.id() == LogicalTypeId::VARCHAR ? expr_str
		                                                       : WriteCast(expr_str, source_type, LogicalType::VARCHAR);
		return "CAST(" + text + " AS " + native_type + ")";
	}
	if (source_type == target_type) {
		return expr_str;
	}
	// DuckDB casts the value to the column type - Postgres would apply an assignment cast
	return WriteCast(expr_str, source_type, target_type);
}

string PostgresSQLWriter::WriteReturningList(const vector<unique_ptr<ParsedExpression>> &returning_list) {
	if (returning_list.empty()) {
		return string();
	}
	// DuckDB only finds the columns of the target
	auto &tables = table_scopes.back();
	tables.erase(tables.begin() + 1, tables.end());
	bool cast_results = true;
	for (auto &expr : returning_list) {
		if (expr->GetExpressionClass() == ExpressionClass::STAR) {
			cast_results = false;
		}
	}
	string result = " RETURNING ";
	for (idx_t i = 0; i < returning_list.size(); i++) {
		if (i > 0) {
			result += ", ";
		}
		auto &expr = *returning_list[i];
		auto expr_str = WriteExpression(expr);
		result += cast_results ? WriteResultCast(expr_str, i) : expr_str;
		if (!expr.GetAlias().empty()) {
			result += " AS " + WriteIdentifier(expr.GetAlias());
		} else if (expr.GetExpressionClass() != ExpressionClass::STAR &&
		           expr.GetExpressionClass() != ExpressionClass::COLUMN_REF) {
			result += " AS " + PostgresUtils::WriteIdentifier(PostgresColumnAlias(expr.ToString(), i));
		}
	}
	return result;
}

TableCatalogEntry &PostgresSQLWriter::GetTargetTable(const TableRef &ref) {
	if (ref.type != TableReferenceType::BASE_TABLE || IsCTEReference(ref.Cast<BaseTableRef>())) {
		throw PostgresPushdownNotSupported("unsupported DML target");
	}
	auto table = LookupTable(ref.Cast<BaseTableRef>());
	if (!table) {
		throw PostgresPushdownNotSupported("DML target table not found");
	}
	return *table;
}

string PostgresSQLWriter::WriteSetClause(const UpdateSetInfo &set_info, TableCatalogEntry &table, bool on_conflict) {
	string result;
	for (idx_t i = 0; i < set_info.columns.size(); i++) {
		if (i > 0) {
			result += ", ";
		}
		auto &column_name = set_info.columns[i];
		if (!table.ColumnExists(column_name)) {
			throw PostgresPushdownNotSupported("column not found");
		}
		auto &column = table.GetColumn(column_name);
		auto &expr = *set_info.expressions[i];
		optional_ptr<const LogicalType> source_type;
		if (on_conflict && expr.GetExpressionClass() == ExpressionClass::COLUMN_REF) {
			// excluded.<column> has the type of the column
			auto &colref = expr.Cast<ColumnRefExpression>();
			auto &names = colref.ColumnNames();
			if (names.size() == 2 && names[0] == "excluded" && table.ColumnExists(names[1])) {
				source_type = &table.GetColumn(names[1]).Type();
			}
		}
		result += WriteColumnName(table, column) + " = " + WriteAssignment(expr, table, column, source_type);
	}
	return result;
}

string PostgresSQLWriter::WriteUpdateNode(const UpdateQueryNode &node) {
	auto &table = GetTargetTable(*node.table);
	string result = WriteCTEMap(node.cte_map);
	table_scopes.emplace_back();
	table_scopes.back().push_back(node.table);
	if (node.from_table) {
		table_scopes.back().push_back(node.from_table);
	}
	result += "UPDATE " + WriteTableRef(*node.table);
	result += " SET " + WriteSetClause(*node.set_info, table, false);
	if (node.from_table) {
		result += " FROM " + WriteTableRef(*node.from_table);
	}
	if (node.set_info->condition) {
		result += " WHERE " + WriteExpression(*node.set_info->condition);
	}
	result += WriteReturningList(node.returning_list);
	table_scopes.pop_back();
	return result;
}

string PostgresSQLWriter::WriteDeleteNode(const DeleteQueryNode &node) {
	GetTargetTable(*node.table);
	string result = WriteCTEMap(node.cte_map);
	table_scopes.emplace_back();
	table_scopes.back().push_back(node.table);
	for (auto &using_clause : node.using_clauses) {
		table_scopes.back().push_back(using_clause);
	}
	result += "DELETE FROM " + WriteTableRef(*node.table);
	for (idx_t i = 0; i < node.using_clauses.size(); i++) {
		result += i == 0 ? " USING " : ", ";
		result += WriteTableRef(*node.using_clauses[i]);
	}
	if (node.condition) {
		result += " WHERE " + WriteExpression(*node.condition);
	}
	result += WriteReturningList(node.returning_list);
	table_scopes.pop_back();
	return result;
}

//! Binds a query with DuckDB: the plan and the types of its result columns - "unsupported_reason" is the reason
//! pushdown is not supported when the query cannot be bound, the binder error is thrown when it is not set
static BoundStatement PostgresBindQuery(ClientContext &context, const Identifier &catalog_name, const QueryNode &node,
                                        const CommonTableExpressionMap &cte_map, const char *unsupported_reason) {
	auto bind_node = node.Copy();
	for (auto &cte : cte_map.map) {
		bind_node->cte_map.map.insert(cte.first, cte.second->Copy());
	}
	PostgresSQLWriter::QualifyTables(*bind_node, catalog_name);
	try {
		auto binder = Binder::CreateBinder(context);
		return binder->Bind(*bind_node);
	} catch (std::exception &) {
		if (!unsupported_reason) {
			throw;
		}
		throw PostgresPushdownNotSupported(unsupported_reason);
	}
}

static PostgresColumnDefault PostgresGetColumnDefault(TableCatalogEntry &table, const ColumnDefinition &column) {
	auto &pg_table = table.Cast<PostgresTableEntry>();
	auto index = column.Logical().index;
	return index < pg_table.column_defaults.size() ? pg_table.column_defaults[index] : PostgresColumnDefault::NONE;
}

static bool PostgresIsNullOrDefault(const ParsedExpression &expr) {
	if (expr.GetExpressionClass() == ExpressionClass::DEFAULT) {
		return true;
	}
	Value value;
	return PostgresCapabilities::TryGetConstantValue(expr, value) && value.IsNull();
}

//! A reference to a table by its schema and name, the scope of expressions that read its columns
static unique_ptr<TableRef> PostgresTargetTableRef(TableCatalogEntry &table) {
	auto target_ref = make_uniq<BaseTableRef>();
	target_ref->SetQualifiedName(QualifiedName(Identifier(), table.ParentSchema().name, table.name));
	return std::move(target_ref);
}

string PostgresSQLWriter::WriteInsertNode(const InsertQueryNode &node) {
	auto table_ptr = LookupTable(node.qualified_name);
	if (!table_ptr) {
		throw PostgresPushdownNotSupported("INSERT target table not found");
	}
	auto &table = *table_ptr;
	// the columns that are inserted into - like the regular INSERT into a Postgres table, values for generated
	// columns must be NULL (and are not sent), and NULL values for columns with a Postgres-side default are
	// replaced with the default
	vector<reference<const ColumnDefinition>> columns;
	if (node.columns.empty()) {
		for (auto &column : table.GetColumns().Physical()) {
			columns.push_back(column);
		}
	} else {
		for (auto &column_name : node.columns) {
			if (!table.ColumnExists(column_name)) {
				throw PostgresPushdownNotSupported("INSERT column not found");
			}
			columns.push_back(table.GetColumn(column_name));
		}
	}
	vector<PostgresColumnDefault> defaults;
	vector<reference<const ColumnDefinition>> target_columns;
	for (auto &column : columns) {
		defaults.push_back(PostgresGetColumnDefault(table, column));
		if (defaults.back() != PostgresColumnDefault::GENERATED) {
			target_columns.push_back(column);
		}
	}
	string result = WriteCTEMap(node.cte_map);
	result += "INSERT INTO " + PostgresUtils::WriteIdentifier(table.ParentSchema().name.GetIdentifierName()) + "." +
	          PostgresUtils::WriteIdentifier(table.name.GetIdentifierName());
	if (node.table_ref && !node.table_ref->alias.empty()) {
		result += " AS " + WriteIdentifier(node.table_ref->alias);
	}
	auto values_list = node.GetValuesList();
	if (!node.default_values && !target_columns.empty()) {
		result += " (";
		for (idx_t i = 0; i < target_columns.size(); i++) {
			result += (i > 0 ? ", " : "") + WriteColumnName(table, target_columns[i]);
		}
		result += ")";
	}
	if (node.default_values) {
		result += " DEFAULT VALUES";
	} else if (values_list) {
		// a VALUES list - every value is converted to the type of its column (this also supports DEFAULT)
		vector<string> rows;
		table_scopes.emplace_back();
		for (auto &values : values_list->values) {
			if (values.size() != columns.size()) {
				throw PostgresPushdownNotSupported("INSERT column count mismatch");
			}
			string row;
			for (idx_t col = 0; col < values.size(); col++) {
				auto &value = *values[col];
				string value_str;
				switch (defaults[col]) {
				case PostgresColumnDefault::GENERATED:
					if (!PostgresIsNullOrDefault(value)) {
						// an error is raised by the regular INSERT
						throw PostgresPushdownNotSupported("INSERT into a generated column");
					}
					continue;
				case PostgresColumnDefault::DEFAULT_VALUE:
					if (PostgresIsNullOrDefault(value)) {
						value_str = "DEFAULT";
						break;
					}
					if (value.GetExpressionClass() != ExpressionClass::CONSTANT &&
					    value.GetExpressionClass() != ExpressionClass::CAST) {
						// the value could be NULL - which is replaced with the default
						throw PostgresPushdownNotSupported(
						    "INSERT of a non-constant value into a column with a default");
					}
					value_str = WriteAssignment(value, table, columns[col]);
					break;
				default:
					value_str = WriteAssignment(value, table, columns[col]);
					break;
				}
				row += (row.empty() ? "" : ", ") + value_str;
			}
			rows.push_back("(" + row + ")");
		}
		table_scopes.pop_back();
		if (target_columns.empty()) {
			result += " DEFAULT VALUES";
			if (rows.size() != 1) {
				throw PostgresPushdownNotSupported("INSERT of multiple rows of default values");
			}
		} else {
			result += " VALUES " + StringUtil::Join(rows, ", ");
		}
	} else {
		for (auto column_default : defaults) {
			if (column_default != PostgresColumnDefault::NONE) {
				// NULL values would have to be replaced with the Postgres-side default
				throw PostgresPushdownNotSupported("INSERT ... SELECT into a column with a default");
			}
		}
		auto &select = *node.select_statement->node;
		auto source_types = PostgresBindQuery(context, catalog.GetName(), select, node.cte_map,
		                                      "cannot determine the types of the inserted values")
		                        .types;
		if (source_types.size() != columns.size()) {
			throw PostgresPushdownNotSupported("INSERT column count mismatch");
		}
		bool requires_casts = false;
		for (idx_t i = 0; i < columns.size(); i++) {
			bool known;
			if (source_types[i] != columns[i].get().Type() ||
			    !PostgresNativeColumnType(table, columns[i], known).empty()) {
				requires_casts = true;
			}
		}
		auto select_str = WriteQueryNode(select);
		if (!requires_casts) {
			result += " " + select_str;
		} else {
			// DuckDB casts the inserted values to the column types - Postgres would apply assignment casts
			string select_list;
			string aliases;
			for (idx_t i = 0; i < columns.size(); i++) {
				auto name = PostgresUtils::WriteIdentifier("c" + to_string(i));
				select_list += (i > 0 ? ", " : "") + WriteAssignmentCast(name, source_types[i], table, columns[i]);
				aliases += (i > 0 ? ", " : "") + name;
			}
			result += " SELECT " + select_list + " FROM (" + select_str + ") AS " +
			          PostgresUtils::WriteIdentifier("insert_values") + "(" + aliases + ")";
		}
	}
	auto target_binding = node.table_ref ? node.table_ref->alias : Identifier();
	if (node.on_conflict_info) {
		result +=
		    WriteOnConflict(*node.on_conflict_info, table, target_binding, target_columns, values_list.get(), columns);
	}
	// node.table_ref is absent without ON CONFLICT, so the scope of the RETURNING list is built from the table
	auto target_table = PostgresTargetTableRef(table);
	target_table->alias = target_binding;
	table_scopes.emplace_back();
	table_scopes.back().push_back(target_table);
	result += WriteReturningList(node.returning_list);
	table_scopes.pop_back();
	return result;
}

string PostgresSQLWriter::WriteOnConflict(const OnConflictInfo &info, TableCatalogEntry &table,
                                          const Identifier &target_binding,
                                          const vector<reference<const ColumnDefinition>> &columns,
                                          optional_ptr<const ExpressionListRef> values_list,
                                          const vector<reference<const ColumnDefinition>> &value_columns) {
	if (info.action_type == OnConflictAction::THROW) {
		return string();
	}
	// the conflict target - DuckDB defaults to the primary key, Postgres requires it for DO UPDATE
	vector<string> conflict_columns;
	for (auto &column_name : info.indexed_columns) {
		if (!table.ColumnExists(column_name)) {
			throw PostgresPushdownNotSupported("ON CONFLICT column not found");
		}
		conflict_columns.push_back(WriteColumnName(table, table.GetColumn(column_name)));
	}
	if (conflict_columns.empty() && info.action_type != OnConflictAction::NOTHING) {
		for (auto &constraint : table.GetConstraints()) {
			if (constraint->type != ConstraintType::UNIQUE) {
				continue;
			}
			auto &unique = constraint->Cast<UniqueConstraint>();
			if (!unique.is_primary_key) {
				continue;
			}
			if (unique.index.index != DConstants::INVALID_INDEX) {
				conflict_columns.push_back(WriteColumnName(table, table.GetColumn(unique.index)));
			} else {
				for (auto &column_name : unique.columns) {
					conflict_columns.push_back(WriteColumnName(table, table.GetColumn(column_name)));
				}
			}
		}
		if (conflict_columns.empty()) {
			throw PostgresPushdownNotSupported("ON CONFLICT DO UPDATE without a primary key");
		}
	}
	string result = " ON CONFLICT";
	if (!conflict_columns.empty()) {
		result += " (" + StringUtil::Join(conflict_columns, ", ") + ")";
	}
	if (info.action_type == OnConflictAction::NOTHING) {
		return result + " DO NOTHING";
	}
	// Postgres raises an error when a row is updated twice by the same statement - only push down VALUES lists
	// where the values of the conflict target are constants that are distinct
	if (!values_list) {
		throw PostgresPushdownNotSupported("ON CONFLICT DO UPDATE with a query");
	}
	vector<idx_t> key_indexes;
	for (auto &conflict_column : conflict_columns) {
		bool found = false;
		for (idx_t i = 0; i < value_columns.size(); i++) {
			if (WriteColumnName(table, value_columns[i]) == conflict_column) {
				key_indexes.push_back(i);
				found = true;
			}
		}
		if (!found) {
			throw PostgresPushdownNotSupported("ON CONFLICT column is not inserted");
		}
	}
	vector<vector<Value>> keys;
	for (auto &row : values_list->values) {
		vector<Value> key;
		for (auto index : key_indexes) {
			Value value;
			if (index >= row.size() || !PostgresCapabilities::TryGetConstantValue(*row[index], value)) {
				throw PostgresPushdownNotSupported("ON CONFLICT DO UPDATE with non-constant keys");
			}
			auto cast_value = value.TryCastAs(context, value_columns[index].get().Type());
			if (!cast_value) {
				throw PostgresPushdownNotSupported("ON CONFLICT DO UPDATE with invalid keys");
			}
			key.push_back(std::move(*cast_value));
		}
		for (auto &other : keys) {
			bool equal = true;
			for (idx_t k = 0; k < key.size(); k++) {
				equal = equal && !key[k].IsNull() && Value::NotDistinctFrom(key[k], other[k]);
			}
			if (equal) {
				throw PostgresPushdownNotSupported("ON CONFLICT DO UPDATE with duplicate keys");
			}
		}
		keys.push_back(std::move(key));
	}
	if (info.action_type == OnConflictAction::REPLACE) {
		// INSERT OR REPLACE updates all inserted columns that are not part of the conflict target
		string set_clause;
		for (auto &column : columns) {
			auto name = WriteColumnName(table, column);
			bool is_conflict_column = false;
			for (auto &conflict_column : conflict_columns) {
				is_conflict_column = is_conflict_column || conflict_column == name;
			}
			if (is_conflict_column) {
				continue;
			}
			set_clause += set_clause.empty() ? "" : ", ";
			set_clause += name + " = " + PostgresUtils::WriteIdentifier("excluded") + "." + name;
		}
		if (set_clause.empty()) {
			return result + " DO NOTHING";
		}
		return result + " DO UPDATE SET " + set_clause;
	}
	// DO UPDATE - the SET expressions can reference the target table and the excluded values
	auto target_table = PostgresTargetTableRef(table);
	auto excluded_table = target_table->Copy();
	excluded_table->alias = Identifier("excluded");
	table_scopes.emplace_back();
	table_scopes.back().push_back(target_table);
	table_scopes.back().push_back(excluded_table);
	target_table->alias = target_binding;
	on_conflict_target = &table;
	on_conflict_depth = query_depth;
	on_conflict_binding = target_binding.empty() ? PostgresUtils::WriteIdentifier(table.name.GetIdentifierName())
	                                             : WriteIdentifier(target_binding);
	result += " DO UPDATE SET " + WriteSetClause(*info.set_info, table, true);
	if (info.set_info->condition) {
		result += " WHERE " + WriteExpression(*info.set_info->condition);
	}
	on_conflict_target = nullptr;
	table_scopes.pop_back();
	return result;
}

string PostgresSQLWriter::WriteMergeNode(const MergeQueryNode &node) {
	auto &table = GetTargetTable(*node.target);
	string result = WriteCTEMap(node.cte_map);
	table_scopes.emplace_back();
	table_scopes.back().push_back(node.target);
	table_scopes.back().push_back(node.source);
	result += "MERGE INTO " + WriteTableRef(*node.target) + " USING " + WriteTableRef(*node.source) + " ON ";
	if (node.join_condition) {
		result += WriteExpression(*node.join_condition);
	} else if (!node.using_columns.empty()) {
		// Postgres has no USING clause for MERGE
		auto target_binding =
		    node.target->alias.empty() ? node.target->Cast<BaseTableRef>().Table() : node.target->alias;
		if (node.source->alias.empty()) {
			throw PostgresPushdownNotSupported("MERGE USING with an unnamed source");
		}
		for (idx_t i = 0; i < node.using_columns.size(); i++) {
			auto &column = node.using_columns[i];
			written_expressions.push_back(make_uniq<ComparisonExpression>(
			    ExpressionType::COMPARE_EQUAL, make_uniq<ColumnRefExpression>(column, target_binding),
			    make_uniq<ColumnRefExpression>(column, node.source->alias)));
			result += (i > 0 ? " AND " : "") + WriteExpression(*written_expressions.back());
		}
	} else {
		result += "TRUE";
	}
	for (auto &entry : node.actions) {
		for (auto &action : entry.second) {
			switch (entry.first) {
			case MergeActionCondition::WHEN_MATCHED:
				result += " WHEN MATCHED";
				break;
			case MergeActionCondition::WHEN_NOT_MATCHED_BY_TARGET:
				result += " WHEN NOT MATCHED";
				break;
			case MergeActionCondition::WHEN_NOT_MATCHED_BY_SOURCE:
				result += " WHEN NOT MATCHED BY SOURCE";
				break;
			}
			if (action->condition) {
				result += " AND " + WriteExpression(*action->condition);
			}
			result += " THEN ";
			switch (action->action_type) {
			case MergeActionType::MERGE_UPDATE:
				result += "UPDATE SET " + WriteSetClause(*action->update_info, table, false);
				break;
			case MergeActionType::MERGE_DELETE:
				result += "DELETE";
				break;
			case MergeActionType::MERGE_DO_NOTHING:
				result += "DO NOTHING";
				break;
			case MergeActionType::MERGE_INSERT: {
				if (action->default_values) {
					result += "INSERT DEFAULT VALUES";
					break;
				}
				vector<reference<const ColumnDefinition>> columns;
				if (action->insert_columns.empty()) {
					for (auto &column : table.GetColumns().Physical()) {
						columns.push_back(column);
					}
				} else {
					for (auto &column_name : action->insert_columns) {
						if (!table.ColumnExists(column_name)) {
							throw PostgresPushdownNotSupported("MERGE INSERT column not found");
						}
						columns.push_back(table.GetColumn(column_name));
					}
				}
				if (columns.size() != action->expressions.size()) {
					throw PostgresPushdownNotSupported("MERGE INSERT column count mismatch");
				}
				string column_list;
				string value_list;
				for (idx_t i = 0; i < columns.size(); i++) {
					auto &value = *action->expressions[i];
					string value_str;
					switch (PostgresGetColumnDefault(table, columns[i])) {
					case PostgresColumnDefault::GENERATED:
						if (!PostgresIsNullOrDefault(value)) {
							throw PostgresPushdownNotSupported("MERGE INSERT into a generated column");
						}
						continue;
					case PostgresColumnDefault::DEFAULT_VALUE:
						if (PostgresIsNullOrDefault(value)) {
							value_str = "DEFAULT";
							break;
						}
						if (value.GetExpressionClass() != ExpressionClass::CONSTANT &&
						    value.GetExpressionClass() != ExpressionClass::CAST) {
							// the value could be NULL - which is replaced with the default by the regular INSERT
							throw PostgresPushdownNotSupported(
							    "MERGE INSERT of a non-constant value into a column with "
							    "a default");
						}
						value_str = WriteAssignment(value, table, columns[i]);
						break;
					default:
						value_str = WriteAssignment(value, table, columns[i]);
						break;
					}
					column_list += (column_list.empty() ? "" : ", ") + WriteColumnName(table, columns[i]);
					value_list += (value_list.empty() ? "" : ", ") + value_str;
				}
				if (column_list.empty()) {
					result += "INSERT DEFAULT VALUES";
				} else {
					result += "INSERT (" + column_list + ") VALUES (" + value_list + ")";
				}
				break;
			}
			default:
				throw InternalException("PostgresSQLWriter: unsupported MERGE action - should have been blocked by "
				                        "SupportsPushdown");
			}
		}
	}
	result += WriteReturningList(node.returning_list);
	table_scopes.pop_back();
	return result;
}

//===--------------------------------------------------------------------===//
// Statements
//===--------------------------------------------------------------------===//
static void PostgresVerifyFunctions(ClientContext &context, QueryNode &query);

//! Raise an error for a call of a function that the user has created, which does not exist in Postgres
static void PostgresVerifyFunction(ClientContext &context, const ParsedExpression &call, CatalogType type) {
	auto &name = call.GetExpressionClass() == ExpressionClass::WINDOW
	                 ? call.Cast<WindowExpression>().GetQualifiedName()
	                 : call.Cast<FunctionExpression>().GetQualifiedName();
	auto entry = Catalog::GetEntry(context, EntryLookupInfo(type, name), OnEntryNotFound::RETURN_NULL);
	if (entry && !entry->internal) {
		throw PostgresPushdownNotSupported(call.ToString());
	}
}

static void PostgresVerifyFunctions(ClientContext &context, ParsedExpression &expr) {
	switch (expr.GetExpressionClass()) {
	case ExpressionClass::FUNCTION:
	case ExpressionClass::WINDOW:
		PostgresVerifyFunction(context, expr, CatalogType::SCALAR_FUNCTION_ENTRY);
		break;
	case ExpressionClass::SUBQUERY:
		PostgresVerifyFunctions(context, *expr.Cast<SubqueryExpression>().SubqueryMutable()->node);
		break;
	default:
		break;
	}
	ParsedExpressionIterator::EnumerateChildren(
	    expr, [&](ParsedExpression &child) { PostgresVerifyFunctions(context, child); });
}

static void PostgresVerifyFunctions(ClientContext &context, QueryNode &query) {
	PostgresSQLWriter::EnumerateExpressions(query,
	                                        [&](ParsedExpression &child) { PostgresVerifyFunctions(context, child); });
	ParsedExpressionIterator::EnumerateQueryNodeChildren(
	    query, [](unique_ptr<ParsedExpression> &) {},
	    [&](TableRef &ref) {
		    if (ref.type == TableReferenceType::TABLE_FUNCTION) {
			    PostgresVerifyFunction(context, *ref.Cast<TableFunctionRef>().function,
			                           CatalogType::TABLE_FUNCTION_ENTRY);
		    }
	    });
}

PostgresWriterResult PostgresSQLWriter::WriteStatement(ClientContext &context, PostgresCatalog &catalog,
                                                       SQLStatement &statement) {
	PostgresSQLWriter writer(context, catalog);
	PostgresWriterResult result;
	switch (statement.type) {
	case StatementType::CREATE_STATEMENT: {
		auto &create = statement.Cast<CreateStatement>();
		switch (create.info->type) {
		case CatalogType::TABLE_ENTRY:
			writer.WriteCreateTable(create, result);
			break;
		case CatalogType::VIEW_ENTRY:
			writer.WriteCreateView(create.info->Cast<CreateViewInfo>(), result);
			break;
		default:
			throw InternalException("PostgresSQLWriter: unsupported CREATE statement - should have been blocked by "
			                        "SupportsPushdown");
		}
		break;
	}
	case StatementType::DROP_STATEMENT: {
		auto &info = *statement.Cast<DropStatement>().info;
		info.SetQualifiedName(writer.ResolveTarget(info.type, info.GetQualifiedName()));
		result.sql = writer.WriteDrop(info, result);
		break;
	}
	case StatementType::ALTER_STATEMENT: {
		auto &info = *statement.Cast<AlterStatement>().info;
		info.SetQualifiedName(writer.ResolveTarget(CatalogType::TABLE_ENTRY, info.GetQualifiedName()));
		result.sql = writer.WriteAlter(info, result);
		break;
	}
	default:
		throw InternalException("PostgresSQLWriter: unsupported statement type - should have been blocked by "
		                        "SupportsPushdown");
	}
	result.requires_time_zone = writer.requires_time_zone;
	if (writer.requires_iso_date_style) {
		result.preliminary_queries.push_back("SET LOCAL DateStyle = 'ISO'");
	}
	return result;
}

static optional_ptr<LogicalCreateTable> PostgresFindCreateTable(LogicalOperator &op) {
	if (op.type == LogicalOperatorType::LOGICAL_CREATE_TABLE) {
		return op.Cast<LogicalCreateTable>();
	}
	for (auto &child : op.children) {
		auto result = PostgresFindCreateTable(*child);
		if (result) {
			return result;
		}
	}
	return nullptr;
}

void PostgresSQLWriter::WriteCreateTable(CreateStatement &statement, PostgresWriterResult &result) {
	auto &info = statement.info->Cast<CreateTableInfo>();
	if (info.query && !Settings::Get<DefaultCollationSetting>(context).empty()) {
		// DuckDB compares the strings in the query with the collation - only the global setting is checked
		// before the statement is pushed down
		throw PostgresPushdownNotSupported("default_collation is set");
	}
	// bind the statement to resolve the column types (and the types of the query of a CREATE TABLE AS)
	auto bind_statement = statement.Copy();
	auto &bind_info = bind_statement->Cast<CreateStatement>().info->Cast<CreateTableInfo>();
	vector<Identifier> schema_path;
	if (!info.GetQualifiedName().Schema().empty()) {
		schema_path.push_back(info.GetQualifiedName().Schema());
	}
	bind_info.SetQualifiedName(
	    QualifiedName::FromCatalogSchema(catalog.GetName(), std::move(schema_path), info.GetQualifiedName().Name()));
	if (bind_info.query) {
		QualifyTables(*bind_info.query->node, catalog.GetName());
	}
	auto binder = Binder::CreateBinder(context);
	auto bound = binder->Bind(*bind_statement);
	auto create_table = PostgresFindCreateTable(*bound.plan);
	if (!create_table) {
		throw InternalException("PostgresSQLWriter: CREATE TABLE statement was not bound to a LogicalCreateTable");
	}
	result.column_check = make_uniq<PostgresColumnCheck>(context, std::move(bound.plan));
	auto &bound_info = create_table->info->Base();
	vector<LogicalType> source_types;
	for (auto &column : bound_info.columns.Logical()) {
		source_types.push_back(column.Type());
	}
	auto table_name = PostgresUtils::WriteIdentifier(create_table->schema.name.GetIdentifierName()) + "." +
	                  PostgresUtils::WriteIdentifier(bound_info.GetTableName().GetIdentifierName());
	if (info.on_conflict == OnCreateConflict::REPLACE_ON_CONFLICT) {
		result.preliminary_queries.push_back("DROP TABLE IF EXISTS " + table_name);
	}
	// the tables of the schema are reloaded - so that the table is also visible when scanning the schema
	result.invalidations.push_back({CatalogType::TABLE_ENTRY, create_table->schema.name.GetIdentifierName(),
	                                bound_info.GetTableName().GetIdentifierName(), true});
	// generate the same CREATE TABLE statement as a regular CREATE TABLE
	bound_info.on_conflict = info.on_conflict == OnCreateConflict::IGNORE_ON_CONFLICT
	                             ? OnCreateConflict::IGNORE_ON_CONFLICT
	                             : OnCreateConflict::ERROR_ON_CONFLICT;
	auto create_sql = GetPostgresCreateTable(bound_info);
	if (StringUtil::EndsWith(create_sql, ";")) {
		create_sql = create_sql.substr(0, create_sql.size() - 1);
	}
	if (!info.query) {
		throw InternalException("PostgresSQLWriter: CREATE TABLE without a query should have been blocked by "
		                        "SupportsPushdown");
	}
	// CREATE TABLE AS - create the table, and fill it with the result of the query
	result.preliminary_queries.push_back(std::move(create_sql));
	auto &query = *info.query->node;
	CollectNames(query);
	auto query_str = WriteQueryNode(query);
	string columns;
	string select_list;
	bool requires_casts = false;
	idx_t index = 0;
	for (auto &column : bound_info.columns.Logical()) {
		auto name = PostgresUtils::WriteIdentifier(column.Name().GetIdentifierName());
		auto alias = PostgresUtils::WriteIdentifier("c" + to_string(index));
		columns += (index > 0 ? ", " : "") + name;
		// the column types are converted to types that are supported by Postgres (e.g. HUGEINT -> DOUBLE)
		auto &source_type = source_types[index];
		auto &target_type = column.Type();
		string value = alias;
		if (source_type != target_type) {
			requires_casts = true;
			value = WriteCast(alias, source_type, target_type);
		}
		select_list += (index > 0 ? ", " : "") + value;
		index++;
	}
	result.sql = "INSERT INTO " + table_name + " (" + columns + ") ";
	if (!requires_casts) {
		result.sql += query_str;
	} else {
		string aliases;
		for (idx_t i = 0; i < index; i++) {
			aliases += (i > 0 ? ", " : "") + PostgresUtils::WriteIdentifier("c" + to_string(i));
		}
		result.sql += "SELECT " + select_list + " FROM (" + query_str + ") AS " +
		              PostgresUtils::WriteIdentifier("insert_values") + "(" + aliases + ")";
	}
	result.changed_rows = true;
}

static NotImplementedException PostgresViewNotSupported(const CreateViewInfo &info,
                                                        const PostgresPushdownNotSupported &ex) {
	return NotImplementedException("Cannot create view \"%s\" - its query cannot be translated to Postgres (%s), use "
	                               "postgres_execute to create the view with a query in the SQL dialect of Postgres",
	                               info.GetViewName().GetIdentifierName(), ex.what());
}

PostgresWriterResult PostgresSQLWriter::WriteViewQuery(ClientContext &context, PostgresCatalog &catalog,
                                                       const Identifier &schema, const CreateViewInfo &info) {
	PostgresWriterResult result;
	auto query = info.query->node->Copy();
	PostgresNameSubqueries(*query);
	// DuckDB looks a table without a schema up in the schema of the view first
	auto binder = Binder::CreateBinder(context);
	binder->SetSearchPath(catalog, schema);
	EnumerateTables(*query, [&](BaseTableRef &base) {
		if (base.GetQualifiedName().Path().size() > 1) {
			return;
		}
		// a view can only read its own database, also when another one has a table with this name
		EntryLookupInfo lookup(CatalogType::TABLE_ENTRY, QualifiedName(catalog.GetName(), Identifier(), base.Table()));
		auto entry = binder->GetCatalogEntry(lookup, OnEntryNotFound::RETURN_NULL);
		if (entry) {
			base.SetQualifiedName(QualifiedName(Identifier(), entry->ParentSchema().name, base.Table()));
		}
	});
	PostgresSQLWriter writer(context, catalog);
	writer.writes_view = true;
	try {
		if (!Settings::Get<DefaultCollationSetting>(context).empty()) {
			// DuckDB compares the strings in the query with the collation
			throw PostgresPushdownNotSupported("default_collation is set");
		}
		catalog.GetCapabilities().VerifyQuery(*query);
		auto bound = writer.BindViewQuery(*query);
		writer.result_types = &bound.types;
		result.column_check = make_uniq<PostgresColumnCheck>(context, std::move(bound.plan));
		result.sql = writer.WriteViewResults(*query, writer.WriteQueryNode(*query));
	} catch (PostgresPushdownNotSupported &ex) {
		throw PostgresViewNotSupported(info, ex);
	}
	return result;
}

string PostgresSQLWriter::WriteViewResults(const QueryNode &query, const string &query_str) {
	vector<Identifier> names;
	auto types = InferQueryTypes(query, names);
	auto written_names = WriteResultNames(names);
	vector<string> columns;
	bool has_changes = false;
	for (idx_t i = 0; i < types.size(); i++) {
		columns.push_back(PostgresResultColumn(i));
		// another part of the query can have the name in another case
		auto name = PostgresUtils::WriteIdentifier(PostgresColumnAlias(names[i].GetIdentifierName(), i));
		has_changes = has_changes || written_names[i] != name;
		written_names[i] = name;
	}
	return has_changes ? PostgresWriteResults(query_str, columns, written_names) : query_str;
}

//! SELECT <expr> FROM <tables> CROSS JOIN <from_table>
static unique_ptr<SelectNode> PostgresCreateProbe(unique_ptr<ParsedExpression> expr,
                                                  const vector<reference<const unique_ptr<TableRef>>> &tables,
                                                  unique_ptr<TableRef> from_table) {
	auto result = make_uniq<SelectNode>();
	result->select_list.push_back(std::move(expr));
	for (idx_t i = tables.size(); i > 0; i--) {
		auto table = tables[i - 1].get()->Copy();
		if (!from_table) {
			from_table = std::move(table);
			continue;
		}
		auto join = make_uniq<JoinRef>(JoinRefType::CROSS);
		join->left = std::move(table);
		join->right = std::move(from_table);
		from_table = std::move(join);
	}
	result->from_table = from_table ? std::move(from_table) : make_uniq<EmptyTableRef>();
	return result;
}

static bool PostgresHasAggregate(const ParsedExpression &expr) {
	bool result = PostgresIsAggregateCall(expr);
	ParsedExpressionIterator::EnumerateChildren(
	    expr, [&](const ParsedExpression &child) { result = result || PostgresHasAggregate(child); });
	return result;
}

void PostgresSQLWriter::InferViewType(const ParsedExpression &expr) {
	auto expr_class = expr.GetExpressionClass();
	if (expr_class == ExpressionClass::CONSTANT || type_cache.find(&expr) != type_cache.end() ||
	    (expr_class == ExpressionClass::COLUMN_REF && !has_column_aliases &&
	     FindColumnTable(expr.Cast<ColumnRefExpression>()))) {
		return;
	}
	auto &tables = table_scopes.back();
	if (expr_class == ExpressionClass::COLUMN_REF) {
		// one probe finds the types of all columns of a table
		auto &column_names = expr.Cast<ColumnRefExpression>().ColumnNames();
		bool has_table = column_names.size() == 2 && !tables.empty();
		bool is_single_table =
		    column_names.size() == 1 && tables.size() == 1 && tables[0].get()->type != TableReferenceType::JOIN;
		if (has_table || is_single_table) {
			for (auto &column :
			     GetColumns(tables, has_table ? column_names[0] : Identifier(), table_scopes.size() - 1)) {
				if (column.first == column_names.back()) {
					type_cache[&expr] = column.second;
					return;
				}
			}
		}
	}
	vector<Identifier> names;
	auto types =
	    InferViewQueryTypes(*PostgresCreateProbe(expr.Copy(), tables, nullptr), table_scopes.size() - 1, names);
	if (types.empty() && select_node && !select_node->groups.group_expressions.empty()) {
		// an aggregate beside a grouping column
		auto probe = unique_ptr_cast<QueryNode, SelectNode>(select_node->Copy());
		probe->cte_map = CommonTableExpressionMap();
		probe->where_clause.reset();
		probe->having.reset();
		probe->modifiers.clear();
		for (auto &entry : probe->select_list) {
			if (PostgresHasAggregate(*entry)) {
				// a key can only refer to the other results
				entry = ConstantExpression::Null();
			}
		}
		probe->select_list.push_back(expr.Copy());
		types = InferViewQueryTypes(*probe, table_scopes.size() - 1, names);
	}
	if (types.empty()) {
		// in a select list DuckDB does not find the table "a" of "a.b" around the query when "a" is a column here
		types = InferViewQueryTypes(*PostgresCreateProbe(expr.Copy(), {}, nullptr), table_scopes.size(), names);
	}
	for (idx_t i = PostgresHasAggregate(expr) ? table_scopes.size() - 1 : 0; types.empty() && i > 0; i--) {
		// an aggregate over the columns of an outer query
		types = InferViewQueryTypes(*PostgresCreateProbe(expr.Copy(), table_scopes[i - 1], nullptr), i - 1, names);
	}
	type_cache[&expr] = types.empty() ? LogicalType(LogicalType::INVALID) : types.back();
}

vector<LogicalType> PostgresSQLWriter::InferViewQueryTypes(const QueryNode &node, idx_t table_scope_count,
                                                           vector<Identifier> &names) {
	bool has_tables = false;
	for (idx_t i = 0; i < table_scope_count; i++) {
		has_tables = has_tables || !table_scopes[i].empty();
	}
	auto types = BindViewProbe(node, table_scope_count, false, names);
	if (types.empty() && has_tables) {
		// it can have columns of the enclosing queries
		types = BindViewProbe(node, table_scope_count, true, names);
	}
	return types;
}

vector<LogicalType> PostgresSQLWriter::BindViewProbe(const QueryNode &node, idx_t table_scope_count, bool has_tables,
                                                     vector<Identifier> &names) {
	const Identifier alias("nested_query");
	auto query = node.Copy();
	auto nest_query = [&](const vector<reference<const unique_ptr<TableRef>>> &tables) {
		auto statement = make_uniq<SelectStatement>();
		statement->node = std::move(query);
		query = PostgresCreateProbe(make_uniq<StarExpression>(alias), tables,
		                            make_uniq<SubqueryRef>(std::move(statement), alias));
	};
	idx_t cte_index = cte_scopes.size();
	while (cte_index > 0 && cte_positions[&cte_scopes[cte_index - 1].get()].table_scope_count > table_scope_count) {
		// a query does not see the CTEs of its subqueries
		cte_index--;
	}
	for (idx_t i = table_scope_count + 1; i > 0; i--) {
		// the CTEs of the queries inside of these tables, then the tables
		for (; cte_index > 0; cte_index--) {
			auto &scope = cte_scopes[cte_index - 1].get();
			auto &position = cte_positions[&scope];
			if (position.table_scope_count + 1 < i) {
				break;
			}
			if (!query->cte_map.map.empty()) {
				nest_query({});
			}
			auto entry = scope.map.begin();
			for (idx_t cte = 0; cte < position.visible_ctes; cte++, ++entry) {
				query->cte_map.map.insert(entry->first, entry->second->Copy());
			}
		}
		if (has_tables && i > 1) {
			nest_query(table_scopes[i - 2]);
		}
	}
	auto old_cte_scopes = std::move(cte_scopes);
	auto old_table_scopes = std::move(table_scopes);
	cte_scopes.clear();
	table_scopes.clear();
	auto types = InferQueryTypes(*query, names);
	cte_scopes = std::move(old_cte_scopes);
	table_scopes = std::move(old_table_scopes);
	return types;
}

void PostgresSQLWriter::VerifyAggregates(const SelectNode &node) {
	bool has_outer_tables = false;
	for (idx_t i = 0; i + 1 < table_scopes.size(); i++) {
		has_outer_tables = has_outer_tables || !table_scopes[i].empty();
	}
	if (!has_outer_tables) {
		return;
	}
	auto &tables = table_scopes.back();
	std::function<void(const ParsedExpression &)> verify = [&](const ParsedExpression &expr) {
		ParsedExpressionIterator::EnumerateChildren(expr, verify);
		if (expr.GetExpressionClass() != ExpressionClass::FUNCTION) {
			return;
		}
		auto &name = expr.Cast<FunctionExpression>().FunctionName().GetIdentifierName();
		if (!PostgresCapabilities::IsAggregateFunction(name) ||
		    (!expr.HasSubquery() && node.groups.group_expressions.empty())) {
			return;
		}
		auto binds_arguments = [&](const vector<reference<const unique_ptr<TableRef>>> &from_tables, bool is_lateral) {
			auto probe = PostgresCreateProbe(ConstantExpression::Null(), from_tables, nullptr);
			ParsedExpressionIterator::EnumerateChildren(
			    expr, [&](const ParsedExpression &child) { probe->select_list.push_back(child.Copy()); });
			vector<Identifier> names;
			return !BindViewProbe(*probe, table_scopes.size() - 1, is_lateral, names).empty();
		};
		bool has_column = false;
		std::function<void(const ParsedExpression &)> find_column = [&](const ParsedExpression &child) {
			if (child.GetExpressionClass() == ExpressionClass::COLUMN_REF) {
				auto names = child.Cast<ColumnRefExpression>().ColumnNames();
				has_column = has_column || HasReferencedColumn(tables, names, table_scopes.size() - 1);
			}
			ParsedExpressionIterator::EnumerateChildren(child, find_column);
		};
		ParsedExpressionIterator::EnumerateChildren(expr, find_column);
		if (has_column || binds_arguments({}, false) || binds_arguments(tables, false)) {
			// the arguments have a column of this query or no column of an outer query
			return;
		}
		// Postgres computes an aggregate in the innermost query whose columns it reads. DuckDB computes it in its own
		// query when a subquery reads them or when they are grouped
		if (binds_arguments({}, true) || !binds_arguments(tables, true)) {
			throw PostgresPushdownNotSupported("aggregate over the columns of an outer query");
		}
	};
	for (auto &expr : node.select_list) {
		verify(*expr);
	}
	if (node.having) {
		verify(*node.having);
	}
	for (auto &modifier : node.modifiers) {
		if (modifier->type == ResultModifierType::ORDER_MODIFIER) {
			for (auto &order : modifier->Cast<OrderModifier>().orders) {
				verify(*order.expression);
			}
		} else if (modifier->type == ResultModifierType::DISTINCT_MODIFIER) {
			for (auto &target : modifier->Cast<DistinctModifier>().distinct_on_targets) {
				verify(*target);
			}
		}
	}
}

string PostgresSQLWriter::WriteCTEQuery(const Identifier &name, const QueryNode &query) {
	if (query.type == QueryNodeType::RECURSIVE_CTE_NODE && query.cte_map.map.find(name) != query.cte_map.map.end()) {
		// DuckDB reads the recursive CTE in the recursive term, Postgres the CTE of the inner WITH
		throw PostgresPushdownNotSupported("the recursive CTE " + name.GetIdentifierName() + " with a CTE of its name");
	}
	if (!writes_view) {
		return WriteQueryNode(query);
	}
	// a CTE knows those in front of it, a recursive one also itself
	auto &scope = cte_scopes.back().get();
	auto index = NumericCast<idx_t>(scope.map.find(name) - scope.map.begin());
	cte_positions[&scope].visible_ctes = index + (query.type == QueryNodeType::RECURSIVE_CTE_NODE ? 1 : 0);
	auto result = WriteQueryNode(query);
	cte_positions[&scope].visible_ctes = scope.map.size();
	return result;
}

void PostgresSQLWriter::AddBranches(const QueryNode &node) {
	vector<reference<const QueryNode>> children;
	bool is_recursive = node.type == QueryNodeType::RECURSIVE_CTE_NODE;
	if (is_recursive) {
		auto &recursive_node = node.Cast<RecursiveCTENode>();
		children = {*recursive_node.left, *recursive_node.right};
	} else if (node.type == QueryNodeType::SET_OPERATION_NODE) {
		for (auto &child : node.Cast<SetOperationNode>().children) {
			children.push_back(*child);
		}
	}
	vector<LogicalType> common_types;
	cte_scopes.push_back(node.cte_map);
	for (auto &child : children) {
		PostgresBranch branch;
		branch.types = InferQueryTypes(child, branch.names);
		if (branch.types.empty()) {
			throw PostgresPushdownNotSupported("set operation with a column of another query");
		}
		for (idx_t i = 0; i < branch.types.size(); i++) {
			if (i == common_types.size()) {
				common_types.push_back(branch.types[i]);
			}
			if (!is_recursive) {
				common_types[i] = LogicalType::ForceMaxLogicalType(context, common_types[i], branch.types[i]);
			}
		}
		branches[&child.get()] = std::move(branch);
	}
	cte_scopes.pop_back();
	for (auto &child : children) {
		branches[&child.get()].common_types = common_types;
	}
}

bool PostgresSQLWriter::TryWriteBranch(const QueryNode &node, string &result) {
	auto entry = branches.find(&node);
	if (entry == branches.end()) {
		return false;
	}
	auto branch = std::move(entry->second);
	branches.erase(entry);
	result = WriteQueryNode(node);
	if (branch.types != branch.common_types) {
		// the DISTINCT and the ORDER BY of the branch are in front of the casts
		vector<string> values;
		auto select = node.type == QueryNodeType::SELECT_NODE ? &node.Cast<SelectNode>() : nullptr;
		bool has_values = select && select->select_list.size() == branch.types.size();
		Value constant;
		for (idx_t i = 0; i < branch.types.size(); i++) {
			auto column = PostgresResultColumn(i);
			if (branch.types[i] == branch.common_types[i]) {
				values.push_back(column);
			} else if (has_values && PostgresCapabilities::TryGetConstantValue(*select->select_list[i], constant)) {
				values.push_back(WriteCommonValue(*select->select_list[i], branch.common_types[i]));
			} else {
				values.push_back(WriteCommonCast(column, branch.types[i], branch.common_types[i]));
			}
		}
		result = PostgresWriteResults(result, values, WriteResultNames(branch.names));
	}
	return true;
}

vector<LogicalType> PostgresSQLWriter::GetValuesTypes(const ExpressionListRef &ref) {
	auto list = make_uniq<ExpressionListRef>();
	for (auto &row : ref.values) {
		list->values.emplace_back();
		for (auto &value : row) {
			list->values.back().push_back(value->Copy());
		}
	}
	list->alias = Identifier("valueslist");
	SelectNode probe;
	probe.select_list.push_back(make_uniq<StarExpression>());
	probe.from_table = std::move(list);
	vector<Identifier> names;
	auto types = InferQueryTypes(probe, names);
	if (types.empty()) {
		throw PostgresPushdownNotSupported("VALUES list with a column of another query");
	}
	return types;
}

string PostgresSQLWriter::WriteValuesRow(const vector<unique_ptr<ParsedExpression>> &values,
                                         const vector<LogicalType> &types) {
	string result;
	for (idx_t i = 0; i < values.size(); i++) {
		result += i > 0 ? ", " : "";
		result += types.empty() ? WriteExpression(*values[i]) : WriteCommonValue(*values[i], types[i]);
	}
	return result;
}

string PostgresSQLWriter::WriteCommonValue(const ParsedExpression &value, const ParsedExpression &expr) {
	return writes_view ? WriteCommonValue(value, InferType(expr)) : WriteExpression(value);
}

static void PostgresVerifyType(const LogicalType &type) {
	if (type.id() == LogicalTypeId::INVALID) {
		throw PostgresPushdownNotSupported("cannot determine the type of a value");
	}
}

string PostgresSQLWriter::WriteCommonValue(const ParsedExpression &value, const LogicalType &target_type) {
	PostgresVerifyType(target_type);
	auto type = InferType(value);
	Value constant;
	if (type != target_type && type.id() != LogicalTypeId::SQLNULL &&
	    PostgresCapabilities::TryGetConstantValue(value, constant)) {
		auto cast_value = constant.TryCastAs(context, target_type);
		if (cast_value && PostgresCapabilities::SupportsValue(*cast_value)) {
			return WriteConstant(*cast_value);
		}
	}
	auto result = WriteExpression(value);
	auto expr_class = value.GetExpressionClass();
	// Postgres can compute a value in another type
	bool is_computed = expr_class != ExpressionClass::CONSTANT && expr_class != ExpressionClass::COLUMN_REF;
	return type == target_type && !is_computed ? result : WriteCommonCast(result, type, target_type);
}

bool PostgresSQLWriter::IsFloatOperation(const vector<reference<const ParsedExpression>> &operands) {
	if (!writes_view || !may_have_float) {
		return false;
	}
	bool has_float = false;
	for (auto &operand : operands) {
		auto type = InferType(operand.get());
		if (type.id() == LogicalTypeId::DOUBLE || !PostgresIsNumericType(type)) {
			return false;
		}
		has_float = has_float || type.id() == LogicalTypeId::FLOAT;
	}
	return has_float;
}

string PostgresSQLWriter::WriteCommonCast(const string &child_str, const LogicalType &source_type,
                                          const LogicalType &target_type) {
	if (source_type.id() == LogicalTypeId::SQLNULL) {
		// Postgres reads two NULLs without a type as text
		return PostgresElementType(target_type).IsNumeric() ? WriteResultCast("NULL", target_type)
		                                                    : WriteConstant(Value(target_type));
	}
	auto &element_type = PostgresElementType(source_type);
	bool is_exact = PostgresIsIntegerType(element_type) || element_type.id() == LogicalTypeId::DECIMAL;
	if (is_exact && (target_type.id() == LogicalTypeId::HUGEINT || target_type.id() == LogicalTypeId::LIST)) {
		return WriteResultCast(child_str, target_type);
	}
	return WriteCast(child_str, source_type, target_type);
}

BoundStatement PostgresSQLWriter::BindViewQuery(QueryNode &query) {
	// bind the query to determine the types DuckDB binds the result to - the view returns these types. The query does
	// not reference an outer query, so DuckDB reports the same error for it as for the view when it cannot be bound
	auto bound = PostgresBindQuery(context, catalog.GetName(), query, CommonTableExpressionMap(), nullptr);
	CollectNames(query);
	// the name of the function of an aliased table function is refused, not replaced
	table_function_aliases.clear();
	// all tables must be tables of this database
	auto query_copy = query.Copy();
	EnumerateTables(*query_copy, [&](BaseTableRef &base) {
		if (!LookupTable(base)) {
			throw BinderException("Views in Postgres can only reference tables of the same database - table %s "
			                      "is not a table of database %s",
			                      base.Table(), catalog.GetName());
		}
		if (!base.column_name_alias.empty()) {
			// the type and the spelling of a column are found by its name in the table
			throw PostgresPushdownNotSupported("list of column aliases of a table");
		}
	});
	PostgresVerifyFunctions(context, *query_copy);
	result_nodes.insert(&query);
	return bound;
}

void PostgresSQLWriter::WriteCreateView(CreateViewInfo &info, PostgresWriterResult &result) {
	auto name = info.GetQualifiedName();
	if (name.Schema().empty()) {
		// the schema that USE has set for this database
		auto schema = ClientData::Get(context).catalog_search_path->GetDefaultSchema(context, catalog.GetName());
		name = QualifiedName(Identifier(), schema ? *schema : Identifier("public"), name.Name());
	}
	auto entry_name = ResolveEntryName(name);
	auto view_query = WriteViewQuery(context, catalog, Identifier(entry_name.first), info);
	result.column_check = std::move(view_query.column_check);
	auto view_name =
	    PostgresUtils::WriteIdentifier(entry_name.first) + "." + PostgresUtils::WriteIdentifier(entry_name.second);
	if (info.on_conflict == OnCreateConflict::REPLACE_ON_CONFLICT) {
		// DuckDB replaces the view regardless of its columns
		result.preliminary_queries.push_back("DROP VIEW IF EXISTS " + view_name);
	}
	// the tables of the schema are reloaded - so that the view is also visible when scanning the schema
	result.invalidations.push_back({CatalogType::VIEW_ENTRY, entry_name.first, entry_name.second, true});
	result.sql = "CREATE VIEW " + view_name;
	if (!info.aliases.empty()) {
		result.sql += " (";
		for (idx_t i = 0; i < info.aliases.size(); i++) {
			result.sql += (i > 0 ? ", " : "") + PostgresUtils::WriteIdentifier(info.aliases[i].GetIdentifierName());
		}
		result.sql += ")";
	}
	result.sql += " AS " + view_query.sql;
}

pair<string, string> PostgresSQLWriter::ResolveEntryName(const QualifiedName &name) {
	auto table = LookupTable(name);
	if (table) {
		return make_pair(table->ParentSchema().name.GetIdentifierName(), table->name.GetIdentifierName());
	}
	Identifier schema_name = name.Schema();
	if (schema_name.empty()) {
		auto default_schema = catalog.GetDefaultSchema();
		schema_name = default_schema ? *default_schema : Identifier("public");
	}
	return make_pair(schema_name.GetIdentifierName(), name.Name().GetIdentifierName());
}

//! Whether a schema has a sequence, the catalog does not know the sequences
static bool PostgresHasSequence(PostgresTransaction &transaction, const Identifier &schema, const Identifier &name) {
	auto result = transaction.Query("SELECT 1 FROM pg_class c JOIN pg_namespace n ON n.oid = c.relnamespace WHERE "
	                                "c.relkind = 'S' AND n.nspname = " +
	                                PostgresUtils::WriteLiteral(schema.GetIdentifierName()) +
	                                " AND c.relname = " + PostgresUtils::WriteLiteral(name.GetIdentifierName()));
	return result->Count() > 0;
}

QualifiedName PostgresSQLWriter::ResolveTarget(CatalogType type, const QualifiedName &name) {
	if (name.Schema().empty()) {
		auto schemas = ClientData::Get(context).catalog_search_path->GetSchemasForCatalog(catalog.GetName());
		for (auto &schema : schemas) {
			EntryLookupInfo lookup(type, QualifiedName(catalog.GetName(), schema, name.Name()));
			bool exists = type == CatalogType::SEQUENCE_ENTRY
			                  ? PostgresHasSequence(PostgresTransaction::Get(context, catalog), schema, name.Name())
			                  : Catalog::GetEntry(context, lookup, OnEntryNotFound::RETURN_NULL) != nullptr;
			if (exists) {
				return QualifiedName(Identifier(), schema, name.Name());
			}
		}
	}
	return name;
}

string PostgresSQLWriter::WriteQualifiedTableName(const QualifiedName &name) {
	auto entry_name = ResolveEntryName(name);
	return PostgresUtils::WriteIdentifier(entry_name.first) + "." + PostgresUtils::WriteIdentifier(entry_name.second);
}

void PostgresSQLWriter::VerifyEntryExists(CatalogType type, const QualifiedName &name) {
	// raise the same error as the regular statement when the entry does not exist
	if (type == CatalogType::SCHEMA_ENTRY) {
		Catalog::GetSchema(context, catalog.GetName(), name.Name(), OnEntryNotFound::THROW_EXCEPTION);
		return;
	}
	Identifier schema_name = name.Schema();
	if (schema_name.empty()) {
		auto default_schema = catalog.GetDefaultSchema();
		schema_name = default_schema ? *default_schema : Identifier("public");
	}
	EntryLookupInfo lookup(type, QualifiedName(catalog.GetName(), schema_name, name.Name()));
	Catalog::GetEntry(context, lookup, OnEntryNotFound::THROW_EXCEPTION);
}

string PostgresSQLWriter::WriteDrop(const DropInfo &info, PostgresWriterResult &write_result) {
	if (info.if_not_found != OnEntryNotFound::RETURN_NULL) {
		VerifyEntryExists(info.type, info.GetQualifiedName());
	}
	PostgresCacheInvalidation invalidation;
	invalidation.type = info.type;
	if (info.type == CatalogType::SCHEMA_ENTRY) {
		invalidation.name = info.GetQualifiedName().Name().GetIdentifierName();
	} else {
		auto entry_name = ResolveEntryName(info.GetQualifiedName());
		invalidation.schema = entry_name.first;
		invalidation.name = entry_name.second;
	}
	if (info.type != CatalogType::SEQUENCE_ENTRY) {
		// sequences are not cached
		write_result.invalidations.push_back(std::move(invalidation));
	}
	string result = "DROP ";
	switch (info.type) {
	case CatalogType::TABLE_ENTRY:
		result += "TABLE ";
		break;
	case CatalogType::VIEW_ENTRY:
		result += "VIEW ";
		break;
	case CatalogType::SCHEMA_ENTRY:
		result += "SCHEMA ";
		break;
	case CatalogType::INDEX_ENTRY:
		result += "INDEX ";
		break;
	case CatalogType::SEQUENCE_ENTRY:
		result += "SEQUENCE ";
		break;
	case CatalogType::TYPE_ENTRY:
		result += "TYPE ";
		break;
	default:
		throw InternalException("PostgresSQLWriter: unsupported DROP statement - should have been blocked by "
		                        "SupportsPushdown");
	}
	if (info.if_not_found == OnEntryNotFound::RETURN_NULL) {
		result += "IF EXISTS ";
	}
	if (info.type == CatalogType::SCHEMA_ENTRY) {
		result += PostgresUtils::WriteIdentifier(info.GetQualifiedName().Name().GetIdentifierName());
	} else {
		result += WriteQualifiedTableName(info.GetQualifiedName());
	}
	if (info.cascade) {
		result += " CASCADE";
	}
	return result;
}

string PostgresSQLWriter::WriteAlter(const AlterInfo &info, PostgresWriterResult &write_result) {
	auto &alter_info = info.Cast<AlterTableInfo>();
	if (alter_info.if_not_found != OnEntryNotFound::RETURN_NULL) {
		VerifyEntryExists(CatalogType::TABLE_ENTRY, alter_info.GetQualifiedName());
	}
	// like a regular ALTER TABLE, all tables of the schema are reloaded (e.g. because of renamed tables)
	PostgresCacheInvalidation invalidation;
	invalidation.type = CatalogType::TABLE_ENTRY;
	invalidation.schema = ResolveEntryName(alter_info.GetQualifiedName()).first;
	invalidation.all_tables = true;
	write_result.invalidations.push_back(std::move(invalidation));
	auto table = LookupTable(alter_info.GetQualifiedName());
	auto column_name = [&](const Identifier &name) {
		if (table && table->ColumnExists(name)) {
			return WriteColumnName(*table, table->GetColumn(name));
		}
		return PostgresUtils::WriteIdentifier(name.GetIdentifierName());
	};
	string result = "ALTER TABLE ";
	if (alter_info.if_not_found == OnEntryNotFound::RETURN_NULL) {
		result += "IF EXISTS ";
	}
	result += WriteQualifiedTableName(alter_info.GetQualifiedName());
	switch (alter_info.alter_table_type) {
	case AlterTableType::RENAME_TABLE:
		return result + " RENAME TO " +
		       PostgresUtils::WriteIdentifier(alter_info.Cast<RenameTableInfo>().new_table_name.GetIdentifierName());
	case AlterTableType::RENAME_COLUMN: {
		auto &rename_info = alter_info.Cast<RenameColumnInfo>();
		return result + " RENAME COLUMN " + column_name(rename_info.old_name) + " TO " +
		       PostgresUtils::WriteIdentifier(rename_info.new_name.GetIdentifierName());
	}
	case AlterTableType::ADD_COLUMN: {
		auto &add_info = alter_info.Cast<AddColumnInfo>();
		auto &column = add_info.new_column;
		LogicalType type = column.Type();
		if (type.id() == LogicalTypeId::UNBOUND) {
			type = PostgresCapabilities::ResolveType(UnboundType::GetTypeExpression(type)->Cast<TypeExpression>());
		}
		result += " ADD COLUMN ";
		if (add_info.if_column_not_exists) {
			result += "IF NOT EXISTS ";
		}
		return result + PostgresUtils::WriteIdentifier(column.Name().GetIdentifierName()) + " " +
		       PostgresUtils::TypeToString(PostgresUtils::ToPostgresType(type));
	}
	case AlterTableType::REMOVE_COLUMN: {
		auto &remove_info = alter_info.Cast<RemoveColumnInfo>();
		result += " DROP COLUMN ";
		if (remove_info.if_column_exists) {
			result += "IF EXISTS ";
		}
		result += column_name(remove_info.removed_column);
		if (remove_info.cascade) {
			result += " CASCADE";
		}
		return result;
	}
	case AlterTableType::SET_NOT_NULL:
		return result + " ALTER COLUMN " + column_name(alter_info.Cast<SetNotNullInfo>().column_path[0]) +
		       " SET NOT NULL";
	case AlterTableType::DROP_NOT_NULL:
		return result + " ALTER COLUMN " + column_name(alter_info.Cast<DropNotNullInfo>().column_path[0]) +
		       " DROP NOT NULL";
	default:
		throw InternalException("PostgresSQLWriter: unsupported ALTER statement - should have been blocked by "
		                        "SupportsPushdown");
	}
}

//===--------------------------------------------------------------------===//
// Query nodes
//===--------------------------------------------------------------------===//
string PostgresSQLWriter::WriteCTEMap(const CommonTableExpressionMap &cte_map) {
	if (cte_map.map.empty()) {
		return string();
	}
	bool has_recursive = false;
	for (auto &kv : cte_map.map) {
		if (kv.second->query_node && kv.second->query_node->type == QueryNodeType::RECURSIVE_CTE_NODE) {
			has_recursive = true;
			break;
		}
	}
	string result = "WITH ";
	if (has_recursive) {
		result += "RECURSIVE ";
	}
	bool first_cte = true;
	for (auto &kv : cte_map.map) {
		if (!first_cte) {
			result += ", ";
		}
		auto &cte = *kv.second;
		result += WriteIdentifier(kv.first);
		if (!cte.aliases.empty()) {
			result += " (";
			for (idx_t k = 0; k < cte.aliases.size(); k++) {
				if (k > 0) {
					result += ", ";
				}
				result += WriteIdentifier(cte.aliases[k]);
			}
			result += ")";
		}
		result += " AS ";
		switch (cte.materialized) {
		case CTEMaterialize::CTE_MATERIALIZE_ALWAYS:
			result += "MATERIALIZED ";
			break;
		case CTEMaterialize::CTE_MATERIALIZE_NEVER:
			result += "NOT MATERIALIZED ";
			break;
		default:
			break;
		}
		result += "(" + WriteCTEQuery(kv.first, *cte.query_node) + ")";
		first_cte = false;
	}
	result += " ";
	return result;
}

//! The pairs of columns that a join merges
static vector<pair<idx_t, idx_t>> PostgresGetMergedColumns(const JoinRef &join, const vector<PostgresStarColumn> &left,
                                                           const vector<PostgresStarColumn> &right) {
	vector<pair<idx_t, idx_t>> result;
	auto &names = join.using_columns;
	for (idx_t i = 0; i < right.size(); i++) {
		auto name = right[i].expr.get().GetName();
		if (join.ref_type != JoinRefType::NATURAL && std::find(names.begin(), names.end(), name) == names.end()) {
			continue;
		}
		auto left_index = PostgresFindColumn(left, name);
		if (left_index.IsValid() && PostgresFindColumn(right, name).GetIndex() == i) {
			result.emplace_back(left_index.GetIndex(), i);
		}
	}
	return result;
}

const vector<PostgresStarColumn> &PostgresSQLWriter::GetStarColumns(TableRef &ref) {
	auto entry = table_columns.find(&ref);
	if (entry != table_columns.end()) {
		return entry->second;
	}
	vector<PostgresStarColumn> result;
	auto add_column = [&](unique_ptr<ParsedExpression> column, const LogicalType &type,
	                      optional_ptr<const TableRef> table) {
		type_cache[column.get()] = type;
		written_expressions.push_back(std::move(column));
		result.emplace_back(*written_expressions.back(), table);
	};
	if (ref.type != TableReferenceType::JOIN) {
		vector<Identifier> path;
		if (!ref.alias.empty()) {
			path.push_back(ref.alias);
		} else if (ref.type == TableReferenceType::BASE_TABLE) {
			auto &table_ref = ref.Cast<BaseTableRef>();
			auto table = IsCTEReference(table_ref) ? nullptr : LookupTable(table_ref);
			if (table) {
				// the tables of two schemas can have the same name
				path.push_back(table->ParentSchema().name);
			}
			path.push_back(table_ref.Table());
		} else if (ref.type == TableReferenceType::TABLE_FUNCTION) {
			path.push_back(ref.Cast<TableFunctionRef>().function->Cast<FunctionExpression>().FunctionName());
		}
		SelectNode query;
		query.select_list.push_back(make_uniq<StarExpression>());
		query.from_table = ref.Copy();
		vector<Identifier> names;
		auto types = InferViewQueryTypes(query, table_scopes.size(), names);
		if (types.empty() && ref.type != TableReferenceType::EMPTY_FROM) {
			throw PostgresPushdownNotSupported("* over " + ref.ToString());
		}
		for (idx_t i = 0; i < types.size(); i++) {
			path.push_back(names[i]);
			add_column(make_uniq<ColumnRefExpression>(path), types[i], ref);
			path.pop_back();
		}
		return table_columns[&ref] = std::move(result);
	}
	auto &join = ref.Cast<JoinRef>();
	auto &left_columns = GetStarColumns(*join.left);
	// a subquery on the right side can read the columns of the left side
	bool is_lateral =
	    join.ref_type == JoinRefType::CROSS || join.type == JoinType::INNER || join.type == JoinType::LEFT;
	if (is_lateral) {
		table_scopes.push_back({join.left});
	}
	auto &right_columns = GetStarColumns(*join.right);
	if (is_lateral) {
		table_scopes.pop_back();
	}
	if (join.type == JoinType::SEMI || join.type == JoinType::ANTI) {
		for (auto &column : left_columns) {
			// the left side is written as a subquery with the name of its table
			auto names = column.expr.get().Cast<ColumnRefExpression>().ColumnNames();
			if (names.size() > 2) {
				names.erase(names.begin());
			}
			add_column(make_uniq<ColumnRefExpression>(std::move(names)), type_cache[&column.expr.get()], column.table);
		}
		return table_columns[&ref] = std::move(result);
	}
	result = left_columns;
	unordered_set<idx_t> merged_columns;
	for (auto &merged : PostgresGetMergedColumns(join, left_columns, right_columns)) {
		// the merged column stands where the left side has it
		auto &column = result[merged.first];
		auto &right = right_columns[merged.second];
		auto &columns = column.merged_columns;
		if (columns.empty()) {
			columns.push_back(column.expr);
		}
		if (right.merged_columns.empty()) {
			columns.push_back(right.expr);
		}
		columns.insert(columns.end(), right.merged_columns.begin(), right.merged_columns.end());
		merged_columns.insert(merged.second);
		LogicalType common_type;
		if (!writes_view && column.table && right.table) {
			common_type = LogicalType::ForceMaxLogicalType(context, type_cache[&column.expr.get()],
			                                               type_cache[&right.expr.get()]);
		}
		if (join.type == JoinType::RIGHT) {
			column.expr = right.expr;
			column.table = right.table;
			column.is_column = right.is_column;
		}
		if (common_type.id() != LogicalTypeId::INVALID && common_type != type_cache[&column.expr.get()]) {
			// Postgres takes the side with the common type in an INNER JOIN, a cast in the others
			column.table = nullptr;
			column.is_column = join.type == JoinType::INNER;
		}
		if (join.type != JoinType::OUTER && column.expr.get().GetExpressionClass() == ExpressionClass::COLUMN_REF) {
			continue;
		}
		// a FULL JOIN has no side with all values, that stays so in the joins around it
		auto coalesce = make_uniq<OperatorExpression>(ExpressionType::OPERATOR_COALESCE);
		coalesce->SetAlias(column.expr.get().GetName());
		for (auto &child : columns) {
			coalesce->GetChildrenMutable().push_back(child.get().Copy());
			type_cache[coalesce->GetChildren().back().get()] = type_cache[&child.get()];
		}
		written_expressions.push_back(std::move(coalesce));
		column.expr = *written_expressions.back();
		column.table = nullptr;
		column.is_column = false;
	}
	for (idx_t i = 0; i < right_columns.size(); i++) {
		if (merged_columns.count(i) == 0) {
			result.push_back(right_columns[i]);
		}
	}
	return table_columns[&ref] = std::move(result);
}

const vector<PostgresStarColumn> &PostgresSQLWriter::GetStarColumns(TableRef &ref, idx_t table_scope_count) {
	auto scopes = std::move(table_scopes);
	table_scopes.assign(scopes.begin(), scopes.begin() + NumericCast<int64_t>(table_scope_count));
	auto &result = GetStarColumns(ref);
	table_scopes = std::move(scopes);
	return result;
}

const vector<PostgresSQLWriter::StarEntry> &PostgresSQLWriter::GetStarEntries(const SelectNode &node,
                                                                              const ParsedExpression &star) {
	auto entry = star_entries.find(&star);
	if (entry != star_entries.end()) {
		return entry->second;
	}
	vector<StarEntry> result;
	auto &relation = star.Cast<StarExpression>().RelationName();
	if (relation.empty()) {
		for (auto &column : GetStarColumns(*node.from_table, table_scopes.size() - 1)) {
			auto &expr = column.expr.get();
			result.push_back({expr.Copy(), {table_scopes.size(), column.table, {expr.GetName()}, column.is_column}});
		}
	} else {
		for (auto &column : GetColumns({node.from_table}, relation, table_scopes.size() - 1)) {
			// all columns belong to the same table, or are fields of the same column
			auto query_column =
			    result.empty() ? FindQueryColumn({relation, column.first}, table_scopes.size()) : result.back().column;
			query_column.names.back() = column.first;
			result.push_back({make_uniq<ColumnRefExpression>(column.first, relation), std::move(query_column)});
		}
	}
	if (result.empty()) {
		throw PostgresPushdownNotSupported(relation.GetIdentifierName() + ".*");
	}
	return star_entries.emplace(&star, std::move(result)).first->second;
}

string PostgresSQLWriter::WriteMergeCondition(const JoinRef &join) {
	auto &left_columns = GetStarColumns(*join.left);
	auto &right_columns = GetStarColumns(*join.right);
	string result;
	for (auto &merged : PostgresGetMergedColumns(join, left_columns, right_columns)) {
		auto operands = WriteComparisonOperands({left_columns[merged.first].expr, right_columns[merged.second].expr});
		result += (result.empty() ? "" : " AND ") + operands[0] + " = " + operands[1];
	}
	return result;
}

bool PostgresSQLWriter::HasMergedColumns() {
	for (auto &tables : table_scopes) {
		for (auto &table : tables) {
			if (PostgresCapabilities::HasCoalescingJoin(*table.get())) {
				return true;
			}
		}
	}
	return false;
}

optional_ptr<const ParsedExpression> PostgresSQLWriter::FindMergedColumn(const ColumnRefExpression &column_ref) {
	if (column_ref.IsQualified() || !HasMergedColumns()) {
		return nullptr;
	}
	auto &name = column_ref.GetColumnName();
	for (idx_t i = table_scopes.size(); i > 0; i--) {
		idx_t table_count = 0;
		optional_ptr<const ParsedExpression> result;
		for (auto &table : table_scopes[i - 1]) {
			auto &columns = GetStarColumns(*table.get());
			auto index = PostgresFindColumn(columns, name);
			if (!index.IsValid()) {
				continue;
			}
			table_count++;
			if (!columns[index.GetIndex()].merged_columns.empty()) {
				result = columns[index.GetIndex()].expr.get();
			}
		}
		if (result && table_count > 1) {
			throw PostgresPushdownNotSupported("the column " + name.GetIdentifierName() + " of two tables");
		}
		if (table_count > 0) {
			return result;
		}
	}
	return nullptr;
}

bool PostgresSQLWriter::HasWrittenKey(const SelectNode &node) {
	table_scopes.push_back({node.from_table});
	bool result = false;
	for (auto &group : node.groups.group_expressions) {
		auto entry = FindGroupEntry(node, *group);
		bool is_star_column = entry && !PostgresIsEntry(node.select_list, *entry);
		auto &key = entry ? *entry : *group;
		result = result || (!is_star_column && key.GetExpressionClass() == ExpressionClass::COLUMN_REF &&
		                    !PostgresIsColumn(WriteExpressionNode(key)));
	}
	table_scopes.pop_back();
	return result;
}

bool PostgresSQLWriter::MustExpandStars(const SelectNode &node) {
	bool has_star = false;
	bool has_alias = false;
	for (auto &expr : node.select_list) {
		bool is_star = expr->GetExpressionClass() == ExpressionClass::STAR;
		has_star = has_star || is_star;
		has_alias = has_alias || (is_star && !expr->GetAlias().empty());
	}
	if (!has_star) {
		return false;
	}
	if (HasWrittenKey(node)) {
		// Postgres does not find the key in the columns that a star returns
		return true;
	}
	if (!writes_view) {
		return false;
	}
	if (has_alias || PostgresCapabilities::HasCoalescingJoin(node)) {
		// Postgres has no alias for a star and returns the columns of such a join in another order
		return true;
	}
	bool compares_rows = !node.groups.group_expressions.empty();
	for (auto &modifier : node.modifiers) {
		compares_rows = compares_rows || modifier->type != ResultModifierType::LIMIT_MODIFIER;
		if (modifier->type != ResultModifierType::ORDER_MODIFIER || catalog.HasBinaryCollation()) {
			continue;
		}
		for (auto &order : modifier->Cast<OrderModifier>().orders) {
			if (order.expression->GetExpressionClass() == ExpressionClass::CONSTANT) {
				// a position into a star has no expression that a collation can be set for
				return true;
			}
		}
	}
	if (result_nodes.count(&node) > 0 && !compares_rows) {
		// only the view returns the columns
		return false;
	}
	vector<reference<const BaseTableRef>> tables;
	bool only_base_tables = true;
	CollectScopeTables(*node.from_table, tables, only_base_tables);
	for (auto &base : tables) {
		auto table = LookupTable(base.get());
		for (auto &column : table->GetColumns().Logical()) {
			if (!PostgresColumnReadType(*table, column).empty()) {
				return true;
			}
		}
	}
	return false;
}

const SelectNode &PostgresSQLWriter::ExpandStars(const SelectNode &node) {
	auto copy = node.Copy();
	auto &select = copy->Cast<SelectNode>();
	select.select_list.clear();
	table_scopes.push_back({node.from_table});
	vector<pair<QueryColumn, reference<const ColumnRefExpression>>> keys;
	for (auto &group : node.groups.group_expressions) {
		auto entry = FindGroupEntry(node, *group);
		auto &key = entry ? *entry : *group;
		if (key.GetExpressionClass() == ExpressionClass::COLUMN_REF) {
			auto &column_ref = key.Cast<ColumnRefExpression>();
			keys.emplace_back(FindQueryColumn(column_ref.ColumnNames(), table_scopes.size()), column_ref);
		}
	}
	for (auto &expr : node.select_list) {
		if (expr->GetExpressionClass() != ExpressionClass::STAR) {
			select.select_list.push_back(expr->Copy());
			continue;
		}
		for (auto &entry : GetStarEntries(node, *expr)) {
			auto column = entry.expr->Copy();
			if (column->GetExpressionClass() == ExpressionClass::COLUMN_REF &&
			    !column->Cast<ColumnRefExpression>().IsQualified() &&
			    !(FindQueryColumn({column->GetName()}, table_scopes.size()) == entry.column)) {
				// a subquery without a name has it
				throw PostgresPushdownNotSupported("ambiguous column reference " + column->ToString());
			}
			for (auto &key : keys) {
				if (key.first == entry.column) {
					// a column of a subquery has a cast only when it is written without its table
					WriteKeyColumn(key.second, *entry.expr);
					auto names = key.second.get().ColumnNames();
					names.back() = entry.expr->GetName();
					column = make_uniq<ColumnRefExpression>(std::move(names));
					break;
				}
			}
			if (!expr->GetAlias().empty()) {
				column->SetAlias(expr->GetAlias());
			}
			select.select_list.push_back(std::move(column));
		}
	}
	table_scopes.pop_back();
	if (result_nodes.count(&node) > 0) {
		result_nodes.insert(copy.get());
	}
	expanded_nodes.push_back(std::move(copy));
	return expanded_nodes.back()->Cast<SelectNode>();
}

string PostgresSQLWriter::WriteSelectNode(const SelectNode &node) {
	auto outer_select_node = select_node;
	select_node = node;
	if (MustExpandStars(node)) {
		auto &expanded_node = ExpandStars(node);
		select_node = outer_select_node;
		return WriteSelectNode(expanded_node);
	}
	auto outer_grouping_keys = std::move(grouping_keys);
	grouping_keys.clear();
	auto outer_grouped_node = grouped_node;
	auto outer_is_having = is_having;
	if (grouped_node) {
		outer_queries.push_back({GetGroupedQuery(*grouped_node), is_having});
	}
	grouped_node = nullptr;
	is_having = false;
	left_tables.emplace_back();
	string result = WriteCTEMap(node.cte_map);
	table_scopes.emplace_back();
	if (writes_view && (HasMergedColumns() || PostgresCapabilities::HasCoalescingJoin(node))) {
		// the tables do not see the columns of their own FROM clause
		GetStarColumns(*node.from_table);
	}
	if (node.from_table && node.from_table->type != TableReferenceType::EMPTY_FROM) {
		table_scopes.back().push_back(node.from_table);
	}
	if (writes_view) {
		VerifySelectAliases(node);
		VerifyAggregates(node);
	}
	if (node.groups.grouping_sets.size() > 1) {
		grouping_keys = GetGroupingKeys(node);
	}
	optional_ptr<const SelectNode> keys_node = node.groups.group_expressions.empty() && !node.having ? nullptr : &node;
	grouped_node = keys_node;
	result += "SELECT ";
	bool has_distinct = false;
	for (auto &modifier : node.modifiers) {
		if (modifier->type == ResultModifierType::DISTINCT_MODIFIER) {
			has_distinct = true;
			auto &distinct_modifier = modifier->Cast<DistinctModifier>();
			result += "DISTINCT ";
			if (!distinct_modifier.distinct_on_targets.empty()) {
				vector<reference<const ParsedExpression>> targets;
				for (auto &target : distinct_modifier.distinct_on_targets) {
					targets.push_back(*target);
				}
				// the targets must match the leading ORDER BY keys, including their collation
				string target_list;
				for (auto &keys : WriteOrderKeys(targets, &node)) {
					target_list += (target_list.empty() ? "" : ", ") + StringUtil::Join(keys, ", ");
				}
				result += "ON (" + target_list + ") ";
			}
			break;
		}
	}
	// casts are not applied with DISTINCT if the ORDER BY contains expressions (Postgres requires the ORDER BY
	// expressions to appear in the select list then)
	bool allow_casts = !has_distinct;
	if (has_distinct) {
		allow_casts = true;
		for (auto &modifier : node.modifiers) {
			if (modifier->type != ResultModifierType::ORDER_MODIFIER) {
				continue;
			}
			for (auto &order : modifier->Cast<OrderModifier>().orders) {
				auto expr_class = order.expression->GetExpressionClass();
				// a view writes these ORDER BY expressions as references to the results
				if (!writes_view && expr_class != ExpressionClass::CONSTANT &&
				    expr_class != ExpressionClass::COLUMN_REF) {
					allow_casts = false;
				}
			}
		}
	}
	// the types DuckDB binds the result to are known for the result nodes - if the select-list entries map
	// one-to-one to the result columns
	bool use_result_types = result_nodes.count(&node) > 0;
	for (auto &select_expr : node.select_list) {
		if (select_expr->GetExpressionClass() == ExpressionClass::STAR) {
			use_result_types = false;
		}
	}
	for (idx_t i = 0; i < node.select_list.size(); i++) {
		if (i > 0) {
			result += ", ";
		}
		auto &select_expr = *node.select_list[i];
		auto expr_str = WriteExpression(select_expr);
		auto expr_class = select_expr.GetExpressionClass();
		if (expr_class == ExpressionClass::COLUMN_REF && select_expr.GetAlias().empty()) {
			auto &column_ref = select_expr.Cast<ColumnRefExpression>();
			auto name = WriteIdentifier(column_ref.GetColumnName());
			auto field = expr_str.rfind(").");
			bool is_renamed = field != string::npos && expr_str.compare(field + 2, name.size(), name) != 0;
			// DuckDB names a column of an outer query as it is written
			bool is_ambiguous = ambiguous_identifiers.count(column_ref.GetColumnName().GetIdentifierName()) > 0;
			bool is_outer = is_ambiguous && !HasReferencedColumn(table_scopes.back(), column_ref.ColumnNames(),
			                                                     table_scopes.size() - 1);
			if (is_renamed || is_outer || StringUtil::StartsWith(expr_str, "COALESCE(")) {
				// a field has the letters of its type, a key or the column of a FULL JOIN is an expression
				expr_str += " AS " + name;
			}
		}
		if (!allow_casts || expr_class == ExpressionClass::STAR || expr_class == ExpressionClass::COLUMN_REF) {
			result += expr_str;
		} else if (writes_view && expr_class == ExpressionClass::CONSTANT &&
		           InferType(select_expr).id() == LogicalTypeId::VARCHAR) {
			// a set operation gives a literal without a type the type of the other branches
			result += "CAST(" + expr_str + " AS " + WriteType(LogicalType::VARCHAR) + ")";
		} else if (use_result_types) {
			result += WriteResultCast(expr_str, i);
		} else {
			auto type = InferType(select_expr);
			if (writes_view) {
				PostgresVerifyType(type);
			}
			result += type.id() == LogicalTypeId::INVALID ? expr_str : WriteResultCast(expr_str, type);
		}
		if (!select_expr.GetAlias().empty()) {
			result += " AS " + WriteIdentifier(select_expr.GetAlias());
		} else if (select_expr.GetExpressionClass() != ExpressionClass::STAR &&
		           select_expr.GetExpressionClass() != ExpressionClass::COLUMN_REF) {
			// name the column the way DuckDB does - Postgres names e.g. CAST(x AS INTEGER) after "x", which can
			// make references to "x" (e.g. in the ORDER BY) ambiguous, or break references to the column by name
			result += " AS " + WriteIdentifier(PostgresColumnAlias(select_expr.ToString(), i));
		}
	}
	auto select_keys = std::move(grouping_keys);
	grouping_keys.clear();
	grouped_node = nullptr;
	if (node.from_table && node.from_table->type != TableReferenceType::EMPTY_FROM) {
		result += " FROM " + WriteTableRef(*node.from_table);
	}
	if (node.where_clause) {
		result += " WHERE " + WriteExpression(*node.where_clause);
	}
	grouping_keys = std::move(select_keys);
	grouped_node = keys_node;
	bool has_alias = false;
	auto having = node.having ? WriteHaving(node, has_alias) : string();
	if (!node.groups.grouping_sets.empty()) {
		result += " GROUP BY ";
		if (node.groups.grouping_sets.size() == 1) {
			bool first = true;
			for (auto &group_index : node.groups.grouping_sets[0]) {
				if (!first) {
					result += ", ";
				}
				result += WriteGroupingKey(*node.groups.group_expressions[group_index], node, has_alias);
				first = false;
			}
			if (node.groups.grouping_sets[0].empty()) {
				result += "()";
			}
		} else {
			auto &group_keys = GetGroupedQuery(node).keys;
			for (auto key = group_keys.begin(); key != group_keys.end(); ++key) {
				if (std::any_of(group_keys.begin(), key, [&](const GroupKey &other) { return key->IsSame(other); })) {
					// Postgres cannot have one of them NULL
					throw PostgresPushdownNotSupported("two equal keys in GROUPING SETS");
				}
			}
			vector<string> keys;
			for (auto &group : node.groups.group_expressions) {
				keys.push_back(WriteGroupingKey(*group, node, has_alias));
			}
			result += "GROUPING SETS (";
			bool first_set = true;
			for (auto &grouping_set : node.groups.grouping_sets) {
				if (!first_set) {
					result += ", ";
				}
				result += "(";
				bool first = true;
				for (auto &group_index : grouping_set) {
					if (!first) {
						result += ", ";
					}
					result += keys[group_index];
					first = false;
				}
				result += ")";
				first_set = false;
			}
			result += ")";
		}
	}
	if (node.having) {
		result += " HAVING " + having;
	}
	if (node.qualify || node.sample) {
		throw InternalException("PostgresSQLWriter: QUALIFY / SAMPLE should have been blocked by SupportsPushdown");
	}
	result += WriteResultModifiers(node, &node.select_list);
	table_scopes.pop_back();
	select_node = outer_select_node;
	grouping_keys = std::move(outer_grouping_keys);
	grouped_node = outer_grouped_node;
	is_having = outer_is_having;
	if (grouped_node) {
		outer_queries.pop_back();
	}
	grouped_queries.erase(&node);
	left_tables.pop_back();
	return result;
}

string PostgresSQLWriter::WriteSetOperationNode(const SetOperationNode &node) {
	string result = WriteCTEMap(node.cte_map);
	for (idx_t i = 0; i < node.children.size(); i++) {
		if (i > 0) {
			switch (node.setop_type) {
			case SetOperationType::UNION:
				result += node.setop_all ? " UNION ALL " : " UNION ";
				break;
			case SetOperationType::EXCEPT:
				result += node.setop_all ? " EXCEPT ALL " : " EXCEPT ";
				break;
			case SetOperationType::INTERSECT:
				result += node.setop_all ? " INTERSECT ALL " : " INTERSECT ";
				break;
			default:
				throw InternalException("PostgresSQLWriter: unsupported set operation - should have been blocked by "
				                        "SupportsPushdown");
			}
		}
		result += "(" + WriteQueryNode(*node.children[i]) + ")";
	}
	result += WriteResultModifiers(node);
	return result;
}

string PostgresSQLWriter::WriteRecursiveCTENode(const RecursiveCTENode &node) {
	string result = WriteCTEMap(node.cte_map);
	result += "(" + WriteQueryNode(*node.left) + ")";
	result += node.union_all ? " UNION ALL " : " UNION ";
	result += "(" + WriteQueryNode(*node.right) + ")";
	result += WriteResultModifiers(node);
	return result;
}

string PostgresSQLWriter::WriteQueryNode(const QueryNode &node) {
	if (writes_view) {
		string result;
		if (TryWriteBranch(node, result) || TryWriteOrderedResults(node, result)) {
			return result;
		}
	}
	cte_positions[&node.cte_map] = {table_scopes.size(), node.cte_map.map.size()};
	if (writes_view) {
		AddBranches(node);
	}
	query_depth++;
	bool has_ctes = !node.cte_map.map.empty();
	if (has_ctes) {
		cte_scopes.push_back(node.cte_map);
	}
	string result;
	switch (node.type) {
	case QueryNodeType::SELECT_NODE:
		result = WriteSelectNode(node.Cast<SelectNode>());
		break;
	case QueryNodeType::SET_OPERATION_NODE:
		result = WriteSetOperationNode(node.Cast<SetOperationNode>());
		break;
	case QueryNodeType::RECURSIVE_CTE_NODE:
		result = WriteRecursiveCTENode(node.Cast<RecursiveCTENode>());
		break;
	case QueryNodeType::UPDATE_QUERY_NODE:
		result = WriteUpdateNode(node.Cast<UpdateQueryNode>());
		break;
	case QueryNodeType::DELETE_QUERY_NODE:
		result = WriteDeleteNode(node.Cast<DeleteQueryNode>());
		break;
	case QueryNodeType::INSERT_QUERY_NODE:
		result = WriteInsertNode(node.Cast<InsertQueryNode>());
		break;
	case QueryNodeType::MERGE_QUERY_NODE:
		result = WriteMergeNode(node.Cast<MergeQueryNode>());
		break;
	default:
		throw InternalException("PostgresSQLWriter: unsupported query node type - should have been blocked by "
		                        "SupportsPushdown");
	}
	if (has_ctes) {
		cte_scopes.pop_back();
	}
	query_depth--;
	return result;
}

} // namespace duckdb
