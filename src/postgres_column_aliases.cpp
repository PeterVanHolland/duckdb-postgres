#include "postgres_column_aliases.hpp"
#include "postgres_sql_writer.hpp"

#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/expression/star_expression.hpp"
#include "duckdb/parser/expression/subquery_expression.hpp"
#include "duckdb/parser/parsed_expression_iterator.hpp"
#include "duckdb/parser/query_node/delete_query_node.hpp"
#include "duckdb/parser/query_node/insert_query_node.hpp"
#include "duckdb/parser/query_node/merge_query_node.hpp"
#include "duckdb/parser/query_node/recursive_cte_node.hpp"
#include "duckdb/parser/query_node/select_node.hpp"
#include "duckdb/parser/query_node/set_operation_node.hpp"
#include "duckdb/parser/query_node/update_query_node.hpp"
#include "duckdb/parser/tableref/basetableref.hpp"
#include "duckdb/parser/tableref/expressionlistref.hpp"
#include "duckdb/parser/tableref/joinref.hpp"
#include "duckdb/parser/tableref/subqueryref.hpp"
#include "duckdb/parser/tableref/table_function_ref.hpp"
#include "duckdb/planner/bind_context.hpp"

namespace duckdb {

vector<Identifier> PostgresColumnAliases::AddToQueries(QueryNode &statement, const TableLookup &lookup_table,
                                                       ShortenName shorten_name) {
	PostgresColumnAliases aliases(lookup_table, shorten_name);
	aliases.VisitQuery(statement, nullptr);
	return std::move(aliases.renamed_columns);
}

optional_ptr<const vector<Identifier>> PostgresColumnAliases::Scope::Find(Names Scope::*names,
                                                                          const Identifier &name) const {
	auto entry = (this->*names).find(name);
	if (entry != (this->*names).end()) {
		return &entry->second;
	}
	return outer ? outer->Find(names, name) : nullptr;
}

bool PostgresColumnAliases::Scope::HasColumn(const ParsedExpression &expr) const {
	if (expr.GetExpressionClass() != ExpressionClass::COLUMN_REF) {
		return false;
	}
	auto &names = expr.Cast<ColumnRefExpression>().ColumnNames();
	for (auto &table : tables) {
		auto &columns = table.second;
		if ((names.size() == 1 || (names.size() == 2 && names[0] == table.first)) &&
		    std::find(columns.begin(), columns.end(), names.back()) != columns.end()) {
			return true;
		}
	}
	return false;
}

vector<Identifier> PostgresColumnAliases::AddAliases(const vector<Identifier> &names, vector<Identifier> &aliases) {
	if (names.empty()) {
		return names;
	}
	auto result = BindContext::AliasColumnNames(Identifier(), names, aliases);
	// the columns behind the last renamed one need no alias
	idx_t count = aliases.size();
	for (idx_t i = 0; i < result.size(); i++) {
		if (result[i] != (i < aliases.size() ? aliases[i] : names[i])) {
			renamed_columns.push_back(result[i]);
			count = MaxValue<idx_t>(count, i + 1);
		}
	}
	for (idx_t i = aliases.size(); i < count; i++) {
		if (aliased_functions.count(result[i]) > 0) {
			throw PostgresPushdownNotSupported("column of a table function in a query that repeats a column name");
		}
	}
	aliases.assign(result.begin(), result.begin() + NumericCast<int64_t>(count));
	return result;
}

vector<Identifier> PostgresColumnAliases::VisitSelectList(vector<unique_ptr<ParsedExpression>> &select_list,
                                                          const vector<Identifier> &star_columns, const Scope &scope) {
	vector<Identifier> result;
	bool known = true;
	for (idx_t i = 0; i < select_list.size(); i++) {
		auto &expr = *select_list[i];
		if (expr.GetExpressionClass() == ExpressionClass::STAR) {
			auto &relation = expr.Cast<StarExpression>().RelationName();
			auto columns = relation.empty() ? &star_columns : scope.Find(&Scope::tables, relation);
			if (columns && !columns->empty()) {
				result.insert(result.end(), columns->begin(), columns->end());
			} else {
				// e.g. the fields of a row
				known = false;
			}
			continue;
		}
		auto name = expr.GetName();
		auto renamed_count = renamed_columns.size();
		VisitExpression(expr, scope);
		if (expr.GetAlias().empty() && renamed_columns.size() > renamed_count) {
			// the column is named after the text of the expression, which has changed
			expr.SetAlias(Identifier(shorten_name(name.GetIdentifierName(), i)));
		}
		result.push_back(std::move(name));
	}
	return known ? result : vector<Identifier>();
}

vector<Identifier> PostgresColumnAliases::VisitReturningList(vector<unique_ptr<ParsedExpression>> &returning_list,
                                                             const vector<Identifier> &star_columns,
                                                             const Scope &scope) {
	// DuckDB names an expression after its bound form here, only the names of columns are known
	bool known = true;
	for (auto &expr : returning_list) {
		known = known && (!expr->GetAlias().empty() || expr->GetExpressionClass() == ExpressionClass::STAR ||
		                  scope.HasColumn(*expr));
	}
	auto result = VisitSelectList(returning_list, star_columns, scope);
	return known ? result : vector<Identifier>();
}

vector<Identifier> PostgresColumnAliases::VisitTable(TableRef &ref, Scope &scope) {
	vector<Identifier> names;
	auto binding = ref.alias;
	switch (ref.type) {
	case TableReferenceType::JOIN: {
		auto &join = ref.Cast<JoinRef>();
		bool filters_left = join.type == JoinType::SEMI || join.type == JoinType::ANTI;
		if (filters_left && !join.left->column_name_alias.empty()) {
			// the aliases that are added here come behind this check
			throw PostgresPushdownNotSupported("SEMI / ANTI join with column aliases");
		}
		names = VisitTable(*join.left, scope);
		Scope::Names left_tables;
		if (filters_left) {
			left_tables = scope.tables;
		}
		auto right_names = VisitTable(*join.right, scope);
		if (join.condition) {
			VisitExpression(*join.condition, scope);
		}
		if (filters_left) {
			// the right side is not visible behind the join
			scope.tables = std::move(left_tables);
			return names;
		}
		if (names.empty() || right_names.empty()) {
			return vector<Identifier>();
		}
		names.insert(names.end(), right_names.begin(), right_names.end());
		return names;
	}
	case TableReferenceType::BASE_TABLE: {
		auto &base = ref.Cast<BaseTableRef>();
		if (binding.empty()) {
			binding = base.Table();
		}
		auto cte = base.GetQualifiedName().Path().size() == 1 ? scope.Find(&Scope::ctes, base.Table()) : nullptr;
		if (cte) {
			names = *cte;
		} else {
			auto table = lookup_table(base);
			if (table) {
				names = StringsToIdentifiers(table->GetColumns().GetColumnNames());
			}
		}
		names = AddAliases(names, ref.column_name_alias);
		break;
	}
	case TableReferenceType::SUBQUERY: {
		names = VisitQuery(*ref.Cast<SubqueryRef>().subquery->node, &scope);
		names = AddAliases(names, ref.column_name_alias);
		if (binding.empty()) {
			binding = Identifier("unnamed_subquery");
			if (scope.unnamed_subqueries++ > 0) {
				binding = Identifier(binding + to_string(scope.unnamed_subqueries));
			}
		}
		break;
	}
	case TableReferenceType::EXPRESSION_LIST: {
		auto &list = ref.Cast<ExpressionListRef>();
		for (idx_t i = 0; i < list.values[0].size(); i++) {
			names.push_back(i < list.expected_names.size() ? list.expected_names[i] : Identifier("col" + to_string(i)));
		}
		break;
	}
	case TableReferenceType::TABLE_FUNCTION: {
		auto &table_function = ref.Cast<TableFunctionRef>();
		auto &function_name = table_function.function->Cast<FunctionExpression>().FunctionName();
		if (binding.empty()) {
			binding = function_name;
		} else if (ref.column_name_alias.empty()) {
			aliased_functions.insert(function_name);
		}
		// the single column has the name of the table
		names.push_back(binding);
		if (table_function.with_ordinality == OrdinalityType::WITH_ORDINALITY) {
			names.emplace_back("ordinality");
		}
		for (idx_t i = 0; i < names.size() && i < ref.column_name_alias.size(); i++) {
			names[i] = ref.column_name_alias[i];
		}
		break;
	}
	default:
		return names;
	}
	scope.tables[binding] = names;
	return names;
}

void PostgresColumnAliases::VisitExpression(ParsedExpression &expr, const Scope &scope) {
	if (expr.GetExpressionClass() == ExpressionClass::SUBQUERY) {
		auto &query = *expr.Cast<SubqueryExpression>().SubqueryMutable()->node;
		if (visited.count(&query) == 0) {
			VisitQuery(query, &scope);
		}
	}
	ParsedExpressionIterator::EnumerateChildren(expr, [&](ParsedExpression &child) { VisitExpression(child, scope); });
}

vector<Identifier> PostgresColumnAliases::VisitQuery(QueryNode &node, optional_ptr<const Scope> outer) {
	visited.insert(&node);
	Scope scope(outer);
	for (auto &cte : node.cte_map.map) {
		// a CTE reads the ones in front of it
		auto names = VisitQuery(*cte.second->query_node, &scope);
		scope.ctes[cte.first] = AddAliases(names, cte.second->aliases);
	}
	vector<Identifier> result;
	switch (node.type) {
	case QueryNodeType::SELECT_NODE: {
		auto &select = node.Cast<SelectNode>();
		vector<Identifier> columns;
		if (select.from_table) {
			columns = VisitTable(*select.from_table, scope);
		}
		result = VisitSelectList(select.select_list, columns, scope);
		break;
	}
	case QueryNodeType::SET_OPERATION_NODE: {
		auto &children = node.Cast<SetOperationNode>().children;
		result = VisitQuery(*children[0], &scope);
		for (idx_t i = 1; i < children.size(); i++) {
			VisitQuery(*children[i], &scope);
		}
		break;
	}
	case QueryNodeType::RECURSIVE_CTE_NODE: {
		auto &recursive = node.Cast<RecursiveCTENode>();
		result = VisitQuery(*recursive.left, &scope);
		auto aliases = recursive.aliases;
		scope.ctes[recursive.ctename] = AddAliases(result, aliases);
		VisitQuery(*recursive.right, &scope);
		break;
	}
	case QueryNodeType::UPDATE_QUERY_NODE: {
		auto &update = node.Cast<UpdateQueryNode>();
		auto columns = VisitTable(*update.table, scope);
		if (update.from_table) {
			// a star in the RETURNING list has the columns of all tables in Postgres
			VisitTable(*update.from_table, scope);
			columns.clear();
		}
		result = VisitReturningList(update.returning_list, columns, scope);
		break;
	}
	case QueryNodeType::DELETE_QUERY_NODE: {
		auto &del = node.Cast<DeleteQueryNode>();
		auto columns = VisitTable(*del.table, scope);
		for (auto &using_clause : del.using_clauses) {
			VisitTable(*using_clause, scope);
			columns.clear();
		}
		result = VisitReturningList(del.returning_list, columns, scope);
		break;
	}
	case QueryNodeType::INSERT_QUERY_NODE: {
		auto &insert = node.Cast<InsertQueryNode>();
		if (insert.select_statement) {
			VisitQuery(*insert.select_statement->node, &scope);
		}
		break;
	}
	case QueryNodeType::MERGE_QUERY_NODE: {
		auto &merge = node.Cast<MergeQueryNode>();
		VisitTable(*merge.target, scope);
		VisitTable(*merge.source, scope);
		break;
	}
	default:
		throw InternalException("PostgresColumnAliases: unsupported query node type - should have been blocked by "
		                        "SupportsPushdown");
	}
	// the queries inside the expressions of this query, the ones in other places have been visited
	ParsedExpressionIterator::EnumerateQueryNodeChildren(
	    node, [&](unique_ptr<ParsedExpression> &expr) { VisitExpression(*expr, scope); });
	return result;
}

} // namespace duckdb
