#include "postgres_cte_columns.hpp"

#include "postgres_column_check.hpp"
#include "postgres_scanner.hpp"
#include "postgres_utils.hpp"
#include "duckdb/optimizer/optimizer.hpp"
#include "duckdb/parser/expression/subquery_expression.hpp"
#include "duckdb/parser/parsed_expression_iterator.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/tableref/basetableref.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/column_binding_map.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_subquery_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/logical_operator_visitor.hpp"
#include "duckdb/planner/operator/logical_aggregate.hpp"
#include "duckdb/planner/operator/logical_cteref.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_materialized_cte.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "duckdb/planner/operator/logical_recursive_cte.hpp"
#include "duckdb/planner/operator/logical_set_operation.hpp"
#include "duckdb/planner/operator/logical_window.hpp"

namespace duckdb {

namespace {

//! The table index of the expressions that an operator only computes when their result is read
TableIndex ComputedIndex(const LogicalOperator &op) {
	switch (op.type) {
	case LogicalOperatorType::LOGICAL_PROJECTION:
		return op.Cast<LogicalProjection>().table_index;
	case LogicalOperatorType::LOGICAL_WINDOW:
		return op.Cast<LogicalWindow>().window_index;
	case LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY:
		return op.Cast<LogicalAggregate>().aggregate_index;
	default:
		return TableIndex();
	}
}

//! The references to every table name and the computed values of a statement as Postgres gets it
struct PostgresSentStatement {
	bool has_references = false;
	identifier_map_t<idx_t> references;
	column_binding_set_t computations;

	//! Postgres counts the references in the text that it gets, an expression can be in that text more than once
	void CountReferences(ClientContext &context, const string &sql) {
		unique_ptr<QueryNode> node;
		try {
			node = Parser(context).ParseSelectNode(sql);
		} catch (std::exception &) {
			// DuckDB cannot read every text that Postgres can
			return;
		}
		CountReferences(*node);
		has_references = true;
	}

	void CountReferences(QueryNode &node) {
		ParsedExpressionIterator::EnumerateQueryNodeChildren(
		    node, [&](unique_ptr<ParsedExpression> &expr) { CountReferences(*expr); },
		    [&](TableRef &ref) {
			    if (ref.type == TableReferenceType::BASE_TABLE) {
				    references[ref.Cast<BaseTableRef>().Table()]++;
			    }
		    });
	}

	void CountReferences(ParsedExpression &expr) {
		if (expr.GetExpressionClass() == ExpressionClass::SUBQUERY) {
			CountReferences(*expr.Cast<SubqueryExpression>().SubqueryMutable()->node);
		}
		ParsedExpressionIterator::EnumerateChildren(expr, [&](ParsedExpression &child) { CountReferences(child); });
	}

	void AddComputations(LogicalOperator &op) {
		auto computed_index = ComputedIndex(op);
		for (idx_t i = 0; computed_index.IsValid() && i < op.expressions.size(); i++) {
			auto expression_class = op.expressions[i]->GetExpressionClass();
			if (expression_class != ExpressionClass::BOUND_COLUMN_REF &&
			    expression_class != ExpressionClass::BOUND_CONSTANT) {
				computations.insert(ColumnBinding(computed_index, ProjectionIndex(i)));
			}
		}
		if (op.type == LogicalOperatorType::LOGICAL_GET) {
			AddConvertedColumns(op.Cast<LogicalGet>());
		}
		PostgresColumnCheck::EnumerateSubqueries(op, [&](LogicalOperator &subquery) { AddComputations(subquery); });
		for (auto &child : op.children) {
			AddComputations(*child);
		}
	}

	//! Postgres gets a NUMERIC column that DuckDB reads as a DOUBLE with a cast, a value can be out of range
	void AddConvertedColumns(LogicalGet &get) {
		auto bind_data = dynamic_cast<const PostgresBindData *>(get.bind_data.get());
		auto &column_ids = get.GetColumnIds();
		for (idx_t i = 0; bind_data && i < column_ids.size(); i++) {
			auto column = column_ids[i].GetPrimaryIndex();
			if (column < bind_data->postgres_types.size() &&
			    bind_data->postgres_types[column].info == PostgresTypeAnnotation::NUMERIC_AS_DOUBLE) {
				computations.insert(ColumnBinding(get.table_index, ProjectionIndex(i)));
			}
		}
	}
};

void SimplifyExpressions(ExpressionRewriter &rewriter, LogicalOperator &plan) {
	rewriter.VisitOperator(plan);
	std::function<void(LogicalOperator &)> visit = [&](LogicalOperator &op) {
		PostgresColumnCheck::EnumerateSubqueries(
		    op, [&](LogicalOperator &subquery) { SimplifyExpressions(rewriter, subquery); });
		for (auto &child : op.children) {
			visit(*child);
		}
	};
	visit(plan);
}

//! Follows the columns that a bound plan reads, from its result down to the expressions that compute them
class PostgresReadColumns {
public:
	PostgresReadColumns(LogicalOperator &plan, PostgresSentStatement sent_p) : root(plan), sent(std::move(sent_p)) {
		Register(plan);
		for (auto &entry : ctes) {
			auto &cte = entry.second.get();
			auto references = sent.references.find(cte.ctename);
			// without the references every CTE can have more than one
			bool repeated = !sent.has_references || (references != sent.references.end() && references->second > 1);
			// Postgres materializes a CTE that is referenced more than once, a recursive CTE references itself
			if (cte.materialize == CTEMaterialize::CTE_MATERIALIZE_ALWAYS ||
			    (repeated &&
			     (cte.materialize == CTEMaterialize::CTE_MATERIALIZE_DEFAULT || ScansRecursion(*cte.children[0])))) {
				materialized.push_back(cte);
			}
		}
	}

	bool HasUnreadComputation() {
		if (unknown || materialized.empty()) {
			return false;
		}
		auto duckdb_columns = Follow(false);
		auto postgres_columns = Follow(true);
		for (auto &binding : sent.computations) {
			if (postgres_columns.count(binding) > 0 && duckdb_columns.count(binding) == 0) {
				return true;
			}
		}
		return false;
	}

private:
	//! The table index of a UNION ALL or of a recursive CTE with one, a column of it is a column of each child
	static TableIndex UnionIndex(const LogicalOperator &op) {
		if (op.type == LogicalOperatorType::LOGICAL_UNION && op.Cast<LogicalSetOperation>().setop_all) {
			return op.Cast<LogicalSetOperation>().table_index;
		}
		if (op.type == LogicalOperatorType::LOGICAL_RECURSIVE_CTE) {
			auto &cte = op.Cast<LogicalRecursiveCTE>();
			if (cte.union_all && cte.key_targets.empty()) {
				return cte.table_index;
			}
		}
		return TableIndex();
	}

	static bool IsDML(const LogicalOperator &op) {
		switch (op.type) {
		case LogicalOperatorType::LOGICAL_INSERT:
		case LogicalOperatorType::LOGICAL_UPDATE:
		case LogicalOperatorType::LOGICAL_DELETE:
		case LogicalOperatorType::LOGICAL_MERGE_INTO:
			return true;
		default:
			return false;
		}
	}

	//! Whether a plan scans a recursive CTE from inside the query of that CTE, Postgres ignores NOT MATERIALIZED then
	bool ScansRecursion(LogicalOperator &op) {
		bool result =
		    op.type == LogicalOperatorType::LOGICAL_CTE_REF && ctes.count(op.Cast<LogicalCTERef>().cte_index) == 0;
		PostgresColumnCheck::EnumerateSubqueries(
		    op, [&](LogicalOperator &subquery) { result = result || ScansRecursion(subquery); });
		for (auto &child : op.children) {
			result = result || ScansRecursion(*child);
		}
		return result;
	}

	//! Whether the result of an operator has the columns of its children and nothing else reads them
	static bool PassesColumns(const LogicalOperator &op) {
		switch (op.type) {
		case LogicalOperatorType::LOGICAL_FILTER:
		case LogicalOperatorType::LOGICAL_LIMIT:
		case LogicalOperatorType::LOGICAL_ORDER_BY:
		case LogicalOperatorType::LOGICAL_TOP_N:
		case LogicalOperatorType::LOGICAL_DISTINCT:
		case LogicalOperatorType::LOGICAL_COMPARISON_JOIN:
		case LogicalOperatorType::LOGICAL_DEPENDENT_JOIN:
		case LogicalOperatorType::LOGICAL_ANY_JOIN:
		case LogicalOperatorType::LOGICAL_CROSS_PRODUCT:
		case LogicalOperatorType::LOGICAL_MATERIALIZED_CTE:
			return true;
		default:
			return false;
		}
	}

	void Register(LogicalOperator &op) {
		auto computed_index = ComputedIndex(op);
		auto union_index = UnionIndex(op);
		if (computed_index.IsValid()) {
			computed.emplace(computed_index, op);
		} else if (union_index.IsValid()) {
			unions.emplace(union_index, op);
		} else if (op.type == LogicalOperatorType::LOGICAL_CTE_REF) {
			auto &scan = op.Cast<LogicalCTERef>();
			scan_ctes.emplace(scan.table_index, scan.cte_index);
		} else if (op.type == LogicalOperatorType::LOGICAL_MATERIALIZED_CTE) {
			auto &cte = op.Cast<LogicalMaterializedCTE>();
			ctes.emplace(cte.table_index, cte);
		} else if (IsDML(op)) {
			// DuckDB does not run every statement that changes a table as Postgres does
			unknown = true;
		}
		PostgresColumnCheck::EnumerateSubqueries(op, [&](LogicalOperator &subquery) { Register(subquery); });
		for (auto &child : op.children) {
			Register(*child);
		}
	}

	//! The columns that are read, with every column of a CTE that Postgres materializes if asked for
	column_binding_set_t Follow(bool read_materialized) {
		read.clear();
		read_subqueries.clear();
		ReadOperator(root);
		ReadAll(root);
		if (read_materialized) {
			for (auto &cte : materialized) {
				ReadAll(*cte.get().children[0]);
			}
		}
		ReadSources();
		KeepFirstColumns(root);
		return std::move(read);
	}

	//! Reads what an operator and the operators below it compute for every row
	void ReadOperator(LogicalOperator &op) {
		if (op.type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
			for (auto &group : op.Cast<LogicalAggregate>().groups) {
				ReadExpression(*group);
			}
		} else if (!ComputedIndex(op).IsValid() && !UnionIndex(op).IsValid()) {
			LogicalOperatorVisitor::EnumerateExpressions(op,
			                                             [&](unique_ptr<Expression> *expr) { ReadExpression(**expr); });
			if (!PassesColumns(op)) {
				// an operator that is not known here reads all columns of its children
				for (auto &child : op.children) {
					ReadAll(*child);
				}
			}
		}
		for (auto &child : op.children) {
			ReadOperator(*child);
		}
	}

	//! DuckDB keeps the first column of a CTE that it does not inline when nothing reads a column of it
	void KeepFirstColumns(LogicalOperator &op) {
		PostgresColumnCheck::EnumerateSubqueries(op, [&](LogicalOperator &subquery) { KeepFirstColumns(subquery); });
		if (op.type != LogicalOperatorType::LOGICAL_MATERIALIZED_CTE) {
			for (auto &child : op.children) {
				KeepFirstColumns(*child);
			}
			return;
		}
		// what reads the CTE comes first, it can be such a CTE as well
		KeepFirstColumns(*op.children[1]);
		auto columns = op.children[0]->GetColumnBindings();
		if (op.Cast<LogicalMaterializedCTE>().materialize == CTEMaterialize::CTE_MATERIALIZE_ALWAYS &&
		    std::none_of(columns.begin(), columns.end(),
		                 [&](const ColumnBinding &column) { return read.count(column) > 0; })) {
			ReadColumn(*op.children[0], 0);
			ReadSources();
		}
		KeepFirstColumns(*op.children[0]);
	}

	void ReadSources() {
		while (!pending.empty()) {
			auto binding = pending.back();
			pending.pop_back();
			ReadSource(binding);
		}
	}

	void ReadAll(LogicalOperator &op) {
		for (auto &binding : op.GetColumnBindings()) {
			ReadBinding(binding);
		}
	}

	void ReadColumn(LogicalOperator &op, idx_t column) {
		auto bindings = op.GetColumnBindings();
		if (column < bindings.size()) {
			ReadBinding(bindings[column]);
		}
	}

	void ReadBinding(const ColumnBinding &binding) {
		if (read.insert(binding).second) {
			pending.push_back(binding);
		}
	}

	void ReadExpression(Expression &expr) {
		if (expr.GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF) {
			ReadBinding(expr.Cast<BoundColumnRefExpression>().Binding());
			return;
		}
		if (expr.GetExpressionClass() == ExpressionClass::BOUND_SUBQUERY) {
			auto &subquery = expr.Cast<BoundSubqueryExpression>();
			auto &plan = subquery.SubqueryMutable().plan;
			if (plan && read_subqueries.insert(*plan).second) {
				ReadOperator(*plan);
				// an EXISTS does not read the result of its subquery
				if (subquery.GetSubqueryType() != SubqueryType::EXISTS) {
					ReadAll(*plan);
				}
			}
		}
		ExpressionIterator::EnumerateChildren(expr, [&](Expression &child) { ReadExpression(child); });
	}

	//! Reads the expression, the branches of a union or the column of a CTE behind a column
	void ReadSource(const ColumnBinding &binding) {
		auto column = binding.column_index.GetIndex();
		auto op = computed.find(binding.table_index);
		if (op != computed.end()) {
			auto &expressions = op->second.get().expressions;
			if (column < expressions.size()) {
				ReadExpression(*expressions[column]);
			}
			return;
		}
		auto set_operation = unions.find(binding.table_index);
		if (set_operation != unions.end()) {
			for (auto &child : set_operation->second.get().children) {
				ReadColumn(*child, column);
			}
			return;
		}
		auto scan = scan_ctes.find(binding.table_index);
		if (scan == scan_ctes.end()) {
			return;
		}
		auto cte = ctes.find(scan->second);
		if (cte != ctes.end()) {
			ReadColumn(*cte->second.get().children[0], column);
		} else {
			// the scan of a recursive CTE in its own query
			ReadBinding(ColumnBinding(scan->second, binding.column_index));
		}
	}

private:
	LogicalOperator &root;
	PostgresSentStatement sent;
	bool unknown = false;
	unordered_map<TableIndex, reference<LogicalOperator>> computed;
	unordered_map<TableIndex, reference<LogicalOperator>> unions;
	unordered_map<TableIndex, TableIndex> scan_ctes;
	unordered_map<TableIndex, reference<LogicalMaterializedCTE>> ctes;
	vector<reference<LogicalMaterializedCTE>> materialized;
	column_binding_set_t read;
	vector<ColumnBinding> pending;
	reference_set_t<LogicalOperator> read_subqueries;
};

} // namespace

bool PostgresCTEColumns::HasUnreadComputation(ClientContext &context, QueryNode &node, const string &sql) {
	bool has_cte = false;
	ParsedExpressionIterator::EnumerateQueryNodes(
	    node, [&](QueryNode &query_node) { has_cte = has_cte || !query_node.cte_map.map.empty(); });
	if (!has_cte) {
		return false;
	}
	PostgresSentStatement sent;
	sent.CountReferences(context, sql);
	// the expressions of this plan are simplified, so the caller keeps a plan of its own
	auto bind_node = node.Copy();
	auto binder = Binder::CreateBinder(context);
	auto bound = binder->Bind(*bind_node);
	sent.AddComputations(*bound.plan);
	// DuckDB simplifies the expressions before it leaves out the columns that nothing reads
	Optimizer optimizer(*binder, context);
	if (!optimizer.OptimizerDisabled(OptimizerType::EXPRESSION_REWRITER)) {
		SimplifyExpressions(optimizer.rewriter, *bound.plan);
	}
	return PostgresReadColumns(*bound.plan, std::move(sent)).HasUnreadComputation();
}

} // namespace duckdb
