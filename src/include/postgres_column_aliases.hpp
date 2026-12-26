#pragma once

#include "duckdb.hpp"
#include "duckdb/common/identifier.hpp"
#include "duckdb/common/unordered_set.hpp"

namespace duckdb {
class BaseTableRef;
class ParsedExpression;
class QueryNode;
class TableCatalogEntry;
class TableRef;

//! DuckDB renames the columns of a subquery or CTE that repeat a name (x, x becomes x, x_1), Postgres keeps the names.
//! The names of DuckDB are added to the queries of a statement as column aliases, so that both read the same columns
class PostgresColumnAliases {
public:
	using TableLookup = std::function<optional_ptr<TableCatalogEntry>(const BaseTableRef &ref)>;
	//! Shortens the text of an expression to the name it has in Postgres
	using ShortenName = string (*)(const string &name, idx_t index);

	//! Adds the aliases to the queries inside the statement and returns the names of the renamed columns
	static vector<Identifier> AddToQueries(QueryNode &statement, const TableLookup &lookup_table,
	                                       ShortenName shorten_name);

private:
	//! The names of the columns that a query can read, in front of the ones of the queries around it
	struct Scope {
		explicit Scope(optional_ptr<const Scope> outer_p) : outer(outer_p) {
		}

		using Names = identifier_map_t<vector<Identifier>>;

		optional_ptr<const Scope> outer;
		Names ctes;
		Names tables;
		idx_t unnamed_subqueries = 0;

		//! The columns of a CTE or table, from the innermost query that has the name
		optional_ptr<const vector<Identifier>> Find(Names Scope::*names, const Identifier &name) const;
		//! Whether the expression is a column of a table of the query itself
		bool HasColumn(const ParsedExpression &expr) const;
	};

	PostgresColumnAliases(const TableLookup &lookup_table_p, ShortenName shorten_name_p)
	    : lookup_table(lookup_table_p), shorten_name(shorten_name_p) {
	}

	//! These return the names of the columns, none if they are not known
	vector<Identifier> VisitQuery(QueryNode &node, optional_ptr<const Scope> outer);
	vector<Identifier> VisitTable(TableRef &ref, Scope &scope);
	vector<Identifier> VisitSelectList(vector<unique_ptr<ParsedExpression>> &select_list,
	                                   const vector<Identifier> &star_columns, const Scope &scope);
	vector<Identifier> VisitReturningList(vector<unique_ptr<ParsedExpression>> &returning_list,
	                                      const vector<Identifier> &star_columns, const Scope &scope);
	void VisitExpression(ParsedExpression &expr, const Scope &scope);
	vector<Identifier> AddAliases(const vector<Identifier> &names, vector<Identifier> &aliases);

private:
	const TableLookup &lookup_table;
	ShortenName shorten_name;
	unordered_set<const QueryNode *> visited;
	vector<Identifier> renamed_columns;
	//! The table functions with an alias, their column can have the name of the function only in DuckDB
	identifier_set_t aliased_functions;
};

} // namespace duckdb
