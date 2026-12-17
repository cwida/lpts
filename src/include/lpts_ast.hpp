#pragma once

#include "duckdb.hpp"
#include "duckdb/parser/tableref/at_clause.hpp"
#include "duckdb/common/insertion_order_preserving_map.hpp"

namespace duckdb {

//==============================================================================
// AST Node Hierarchy
//==============================================================================
//
// The AST is a dialect-agnostic intermediate representation between DuckDB's
// LogicalOperator tree and the flat CTE list used for SQL generation.
//
// Pipeline: Logical Plan → AST → CTE List → SQL String
//
// Each AST node captures the semantic content of a query operation (table name,
// column names, expressions, join type, etc.) without committing to any SQL
// dialect. The CTE serialization layer is where dialect-specific SQL keywords
// get applied.
//
// Class hierarchy:
//   AstNode (abstract base)
//   ├── AstGetNode             — table scan
//   ├── AstFilterNode          — WHERE clause
//   ├── AstProjectNode         — column selection
//   ├── AstAggregateNode       — GROUP BY
//   ├── AstJoinNode            — JOIN
//   ├── AstUnionNode           — UNION
//   ├── AstSetOperationNode    — EXCEPT / INTERSECT
//   ├── AstInsertNode          — INSERT INTO
//   ├── AstOrderNode           — ORDER BY
//   ├── AstLimitNode           — LIMIT / OFFSET
//   ├── AstDistinctNode        — SELECT DISTINCT
//   ├── AstMaterializedCteNode — materialized CTE wrapper
//   ├── AstCteRefNode          — materialized CTE reference
//   ├── AstDelimGetNode        — duplicate-eliminated correlation scan
//   └── AstDelimJoinNode       — decorrelated subquery join
//==============================================================================

/// Abstract base class for all AST nodes.
class AstNode {
public:
	virtual ~AstNode() = default;

	/// True when DuckDB classifies the complete logical plan as repeatable. Only
	/// meaningful on the root node; the CTE serializer uses it to decide whether
	/// repeated read subplans may be shared.
	bool plan_is_repeatable = false;
	/// Root only: share a repeated read subplan only where it ends in an aggregate, DISTINCT or
	/// window (CommonSubplanReusePolicy::SHARE_AGGREGATES on a repeatable plan).
	bool share_repeated_aggregates = false;
	/// Visible column count of the complete logical query. Internal ORDER BY keys may be
	/// carried through intermediate nodes but must not appear in the final SELECT.
	idx_t visible_output_count = DConstants::INVALID_INDEX;

	/// Child nodes forming the tree structure.
	vector<unique_ptr<AstNode>> children;

	/// Pretty-print this node (and its subtree) with indentation.
	virtual string ToString(int indent = 0) const = 0;

	/// Return the type name of this node (e.g. "Get", "Filter").
	virtual string NodeType() const = 0;

	/// Return this node's CTE-scoped output column names.
	virtual vector<string> OutputColumnNames() const = 0;

	/// Return key-value pairs for box-rendered extra info (used by RenderAstTree).
	virtual InsertionOrderPreservingMap<string> GetExtraInfo() const;

protected:
	/// Helper: produce an indentation string of `indent` spaces.
	static string Indent(int indent);
};

/// Table scan node. Fully implemented as a worked example.
class AstGetNode : public AstNode {
public:
	string catalog;
	vector<string> schema_path;
	string table_name;
	unique_ptr<AtClause> snapshot;
	TableIndex table_index;
	vector<string> column_names;     ///< Physical column names (e.g. "age", "name").
	vector<string> cte_column_names; ///< CTE-scoped names (e.g. "t0_age", "t0_name").
	vector<string> table_filters;    ///< Pushdown filters (as SQL strings).
	idx_t table_function_output_count;
	/// For a table function, the `_tf(...)` column-alias list in the function's *output* order (so the
	/// positional alias maps correctly even when projection pushdown reorders/subsets the columns). Empty
	/// means "use the projected column order" (the legacy behavior, kept for non-native cases).
	vector<string> table_function_alias;
	/// Parallel to `column_names`: true where the entry is a raw SQL expression (a struct field-extraction
	/// pushdown, e.g. `struct_extract(c, 'a')`) that must be emitted verbatim rather than quoted as an
	/// identifier. Empty means "all plain identifiers".
	vector<bool> column_is_expression;

	AstGetNode(string catalog, vector<string> schema_path, string table_name, TableIndex table_index,
	           vector<string> column_names, vector<string> cte_column_names, vector<string> table_filters,
	           idx_t table_function_output_count = DConstants::INVALID_INDEX)
	    : catalog(std::move(catalog)), schema_path(std::move(schema_path)), table_name(std::move(table_name)),
	      table_index(table_index), column_names(std::move(column_names)),
	      cte_column_names(std::move(cte_column_names)), table_filters(std::move(table_filters)),
	      table_function_output_count(table_function_output_count) {
	}

	string ToString(int indent = 0) const override;
	string NodeType() const override {
		return "Get";
	}
	vector<string> OutputColumnNames() const override {
		return cte_column_names;
	}
	InsertionOrderPreservingMap<string> GetExtraInfo() const override;
};

/// WHERE clause node.
class AstFilterNode : public AstNode {
public:
	vector<string> conditions; ///< Filter expressions (e.g. "age > 25").
	/// COLUMN_LIFETIME projection_map: when non-empty, the filter prunes its child's columns to this
	/// subset (indices into the child's output). Empty means pass every child column through.
	vector<ProjectionIndex> projection_map;

	explicit AstFilterNode(vector<string> conditions, vector<ProjectionIndex> projection_map = {})
	    : conditions(std::move(conditions)), projection_map(std::move(projection_map)) {
	}

	string ToString(int indent = 0) const override;
	string NodeType() const override {
		return "Filter";
	}
	vector<string> OutputColumnNames() const override {
		D_ASSERT(children.size() == 1);
		auto child_cols = children[0]->OutputColumnNames();
		if (projection_map.empty()) {
			return child_cols;
		}
		vector<string> pruned;
		pruned.reserve(projection_map.size());
		for (auto idx : projection_map) {
			pruned.push_back(child_cols[idx.GetIndex()]);
		}
		return pruned;
	}
	InsertionOrderPreservingMap<string> GetExtraInfo() const override;
};

/// Column selection / expression node.
class AstProjectNode : public AstNode {
public:
	vector<string> expressions;      ///< Projected expressions / column references (child CTE names).
	vector<string> cte_column_names; ///< CTE-scoped output names (e.g. "t1_name").
	idx_t visible_column_count;      ///< Number of columns visible after pipeline fusion.
	TableIndex table_index;
	bool is_window; ///< True when this projection carries window (OVER) expressions; a fusion boundary.
	bool can_throw; ///< True when evaluating one of the projected expressions can raise a runtime error.

	AstProjectNode(vector<string> expressions, vector<string> cte_column_names, TableIndex table_index,
	               bool is_window = false, idx_t visible_column_count = DConstants::INVALID_INDEX,
	               bool can_throw = false)
	    : expressions(std::move(expressions)), cte_column_names(std::move(cte_column_names)), table_index(table_index),
	      is_window(is_window), can_throw(can_throw) {
		this->visible_column_count =
		    visible_column_count == DConstants::INVALID_INDEX ? this->cte_column_names.size() : visible_column_count;
		D_ASSERT(this->visible_column_count <= this->cte_column_names.size());
	}

	string ToString(int indent = 0) const override;
	string NodeType() const override {
		return "Project";
	}
	vector<string> OutputColumnNames() const override {
		return cte_column_names;
	}
	InsertionOrderPreservingMap<string> GetExtraInfo() const override;
};

/// GROUP BY + aggregate functions node.
class AstAggregateNode : public AstNode {
public:
	vector<string> group_by_columns;      ///< GROUP BY column references (child CTE names).
	string group_by_clause;               ///< Full GROUP BY clause body; may include GROUPING SETS.
	vector<string> aggregate_expressions; ///< Aggregate function strings (e.g. "sum(t0_amount)").
	vector<string> cte_column_names;      ///< CTE-scoped output names (e.g. "t2_region", "t3_aggregate_0").

	AstAggregateNode(vector<string> group_by_columns, string group_by_clause, vector<string> aggregate_expressions,
	                 vector<string> cte_column_names)
	    : group_by_columns(std::move(group_by_columns)), group_by_clause(std::move(group_by_clause)),
	      aggregate_expressions(std::move(aggregate_expressions)), cte_column_names(std::move(cte_column_names)) {
	}

	string ToString(int indent = 0) const override;
	string NodeType() const override {
		return "Aggregate";
	}
	vector<string> OutputColumnNames() const override {
		return cte_column_names;
	}
	InsertionOrderPreservingMap<string> GetExtraInfo() const override;
};

/// JOIN node.
class AstJoinNode : public AstNode {
public:
	JoinType join_type;
	vector<string> conditions;         ///< Join conditions as strings (e.g. "(t0_id = t1_user_id)").
	vector<string> cte_column_names;   ///< All output column names (left ++ right + mark if MARK join).
	vector<string> select_expressions; ///< Explicit SELECT expressions for projection-map joins.
	string mark_expression;            ///< For MARK→LEFT conversion: "(rhs_key IS NOT NULL)" expression.
	/// For a MARK join with exactly one NULL-propagating comparison, the left/right key SQL of that
	/// comparison, plus the null-safe correlation conditions. Used to build the 3-valued mark
	/// (TRUE/FALSE/NULL) the SQL semantics of IN/ANY/ALL require. Empty otherwise.
	string mark_lhs_key;
	string mark_rhs_key;
	vector<string> mark_correlation_conditions;
	/// One clause per NULL-propagating membership comparison, `((lhs op rhs) OR lhs IS NULL OR rhs IS NULL)`,
	/// AND-ed to form the 3-valued mark's "indeterminate" test. Non-empty for IN/ANY/ALL (single or
	/// multi-column); empty for EXISTS (2-valued).
	vector<string> mark_membership_conditions;
	/// Parallel per-membership pieces (rendered comparison, lhs SQL, rhs SQL) plus whether any join
	/// condition is `=`/`IS NOT DISTINCT FROM`. A multi-condition mark join WITHOUT any equality executes
	/// as a nested-loop join whose conditions match INDEPENDENTLY (per-condition OR, e.g. a decomposed
	/// row `!=` from `x != ANY(...)`/`= ALL(...)`), needing a different rendering than the hash join's
	/// per-row AND.
	vector<string> mark_membership_comparisons;
	vector<string> mark_membership_lhs;
	vector<string> mark_membership_rhs;
	bool mark_join_has_equality = false;
	bool native_mark_syntax_supported = true;
	bool is_asof; ///< True for DuckDB ASOF JOIN.

	AstJoinNode(JoinType join_type, vector<string> conditions, vector<string> cte_column_names,
	            string mark_expression = "", bool is_asof = false, vector<string> select_expressions = {})
	    : join_type(join_type), conditions(std::move(conditions)), cte_column_names(std::move(cte_column_names)),
	      select_expressions(std::move(select_expressions)), mark_expression(std::move(mark_expression)),
	      is_asof(is_asof) {
	}

	string ToString(int indent = 0) const override;
	string NodeType() const override {
		return "Join";
	}
	vector<string> OutputColumnNames() const override {
		return cte_column_names;
	}
	InsertionOrderPreservingMap<string> GetExtraInfo() const override;
};

/// POSITIONAL JOIN node.
class AstPositionalJoinNode : public AstNode {
public:
	vector<string> cte_column_names; ///< All output column names (left ++ right).

	explicit AstPositionalJoinNode(vector<string> cte_column_names) : cte_column_names(std::move(cte_column_names)) {
	}

	string ToString(int indent = 0) const override;
	string NodeType() const override {
		return "PositionalJoin";
	}
	vector<string> OutputColumnNames() const override {
		return cte_column_names;
	}
	InsertionOrderPreservingMap<string> GetExtraInfo() const override;
};

/// TABLESAMPLE / USING SAMPLE node.
class AstSampleNode : public AstNode {
public:
	string sample_clause;            ///< e.g. "reservoir(20 ROWS) REPEATABLE (11)".
	vector<string> cte_column_names; ///< passthrough from child.

	AstSampleNode(string sample_clause, vector<string> cte_column_names)
	    : sample_clause(std::move(sample_clause)), cte_column_names(std::move(cte_column_names)) {
	}

	string ToString(int indent = 0) const override;
	string NodeType() const override {
		return "Sample";
	}
	vector<string> OutputColumnNames() const override {
		return cte_column_names;
	}
	InsertionOrderPreservingMap<string> GetExtraInfo() const override;
};

/// UNION / UNION ALL node.
class AstUnionNode : public AstNode {
public:
	bool is_union_all;
	vector<string> cte_column_names; ///< Output column names derived from the left-hand side.

	AstUnionNode(bool is_union_all, vector<string> cte_column_names)
	    : is_union_all(is_union_all), cte_column_names(std::move(cte_column_names)) {
	}

	string ToString(int indent = 0) const override;
	string NodeType() const override {
		return "Union";
	}
	vector<string> OutputColumnNames() const override {
		return cte_column_names;
	}
	InsertionOrderPreservingMap<string> GetExtraInfo() const override;
};

/// EXCEPT / INTERSECT node.
class AstSetOperationNode : public AstNode {
public:
	string op_name;
	bool is_all;
	vector<string> cte_column_names;  ///< Output column names derived from the left-hand side.
	vector<string> output_collations; ///< DuckDB comparison collation for each output column, or empty.

	AstSetOperationNode(string op_name, bool is_all, vector<string> cte_column_names, vector<string> output_collations)
	    : op_name(std::move(op_name)), is_all(is_all), cte_column_names(std::move(cte_column_names)),
	      output_collations(std::move(output_collations)) {
	}

	string ToString(int indent = 0) const override;
	string NodeType() const override {
		return "SetOperation";
	}
	vector<string> OutputColumnNames() const override {
		return cte_column_names;
	}
	InsertionOrderPreservingMap<string> GetExtraInfo() const override;
};

/// INSERT INTO node.
class AstInsertNode : public AstNode {
public:
	string target_table;
	OnConflictAction action_type;

	AstInsertNode(string target_table, OnConflictAction action_type)
	    : target_table(std::move(target_table)), action_type(action_type) {
	}

	string ToString(int indent = 0) const override;
	string NodeType() const override {
		return "Insert";
	}
	vector<string> OutputColumnNames() const override {
		return vector<string>();
	}
	InsertionOrderPreservingMap<string> GetExtraInfo() const override;
};

/// ORDER BY node — wraps child with ORDER BY clause.
class AstOrderNode : public AstNode {
public:
	vector<string> order_items;             ///< e.g. "t1_age DESC", "t0_name ASC"
	vector<string> cte_column_names;        ///< passthrough from child.
	vector<ProjectionIndex> projection_map; ///< COLUMN_LIFETIME pruning map, when ORDER drops child columns.

	AstOrderNode(vector<string> order_items, vector<string> cte_column_names,
	             vector<ProjectionIndex> projection_map = {})
	    : order_items(std::move(order_items)), cte_column_names(std::move(cte_column_names)),
	      projection_map(std::move(projection_map)) {
	}

	string ToString(int indent = 0) const override;
	string NodeType() const override {
		return "Order";
	}
	vector<string> OutputColumnNames() const override {
		return cte_column_names;
	}
};

/// LIMIT / OFFSET node.
class AstLimitNode : public AstNode {
public:
	string limit_str;  ///< e.g. "10", or empty if no LIMIT.
	string offset_str; ///< e.g. "5", or empty if no OFFSET.
	bool limit_needs_child_scalar;
	bool offset_needs_child_scalar;
	bool is_percentage;
	vector<string> cte_column_names; ///< passthrough from child.

	AstLimitNode(string limit_str, string offset_str, bool limit_needs_child_scalar, bool offset_needs_child_scalar,
	             vector<string> cte_column_names, bool is_percentage)
	    : limit_str(std::move(limit_str)), offset_str(std::move(offset_str)),
	      limit_needs_child_scalar(limit_needs_child_scalar), offset_needs_child_scalar(offset_needs_child_scalar),
	      is_percentage(is_percentage), cte_column_names(std::move(cte_column_names)) {
	}

	string ToString(int indent = 0) const override;
	string NodeType() const override {
		return "Limit";
	}
	vector<string> OutputColumnNames() const override {
		return cte_column_names;
	}
};

/// TOP_N node — ORDER BY + constant LIMIT/OFFSET fused by the TOP_N optimizer.
class AstTopNNode : public AstNode {
public:
	vector<string> order_items;      ///< e.g. "t1_age DESC", "t0_name ASC"
	idx_t limit;                     ///< always constant (TopN only fires for constant limits)
	idx_t offset;                    ///< 0 if no offset
	vector<string> cte_column_names; ///< passthrough from child.

	AstTopNNode(vector<string> order_items, idx_t limit, idx_t offset, vector<string> cte_column_names)
	    : order_items(std::move(order_items)), limit(limit), offset(offset),
	      cte_column_names(std::move(cte_column_names)) {
	}

	string ToString(int indent = 0) const override;
	string NodeType() const override {
		return "TopN";
	}
	vector<string> OutputColumnNames() const override {
		return cte_column_names;
	}
};

/// SELECT DISTINCT node.
class AstDistinctNode : public AstNode {
public:
	vector<string> cte_column_names; ///< passthrough from child.
	/// DISTINCT ON: keep one row per `distinct_on_targets` group, choosing by `distinct_on_orders`.
	/// When false this is a plain SELECT DISTINCT (targets/orders empty).
	bool is_distinct_on = false;
	vector<string> distinct_on_targets; ///< rendered ON expressions (PARTITION BY keys).
	vector<string> distinct_on_orders;  ///< rendered "expr ASC/DESC NULLS ..." items (may be empty).

	explicit AstDistinctNode(vector<string> cte_column_names) : cte_column_names(std::move(cte_column_names)) {
	}

	string ToString(int indent = 0) const override;
	string NodeType() const override {
		return "Distinct";
	}
	vector<string> OutputColumnNames() const override {
		return cte_column_names;
	}
};

/// Materialized CTE node: wraps a CTE body + outer query.
/// children[0] = CTE body AST, children[1] = outer query AST.
/// Used to correctly order Phase-2 flattening so CTE_REF nodes can look up the body CTE name.
class AstMaterializedCteNode : public AstNode {
public:
	TableIndex cte_table_index; ///< table_index from LogicalMaterializedCTE (key for CTE_REF lookup).
	bool force_materialization; ///< True only for an explicit SQL AS MATERIALIZED boundary.

	AstMaterializedCteNode(TableIndex cte_table_index_p, bool force_materialization_p)
	    : cte_table_index(cte_table_index_p), force_materialization(force_materialization_p) {
	}

	string ToString(int indent = 0) const override;
	string NodeType() const override {
		return "MaterializedCte";
	}
	vector<string> OutputColumnNames() const override {
		D_ASSERT(children.size() == 2);
		return children[1]->OutputColumnNames();
	}
};

/// CTE reference node: a scan of a previously-defined materialized CTE body.
/// Has no children. The body CTE name is resolved in Phase 2 via cte_table_index.
class AstCteRefNode : public AstNode {
public:
	TableIndex cte_table_index;      ///< Matches AstMaterializedCteNode::cte_table_index.
	vector<string> cte_column_names; ///< Output column names for this CTE scan (e.g. "tN_supplier_no").

	AstCteRefNode(TableIndex cte_table_index_p, vector<string> cte_column_names_p)
	    : cte_table_index(cte_table_index_p), cte_column_names(std::move(cte_column_names_p)) {
	}

	string ToString(int indent = 0) const override;
	string NodeType() const override {
		return "CteRef";
	}
	vector<string> OutputColumnNames() const override {
		return cte_column_names;
	}
};

/// Recursive CTE node: wraps the anchor and recursive-step subtrees.
/// children[0] = anchor AST subtree, children[1] = recursive step AST subtree.
/// The self-referencing CTE_REF nodes inside the recursive step have cte_table_index
/// matching this node's cte_table_index.
class AstRecursiveCteNode : public AstNode {
public:
	TableIndex cte_table_index;      ///< table_index from LogicalRecursiveCTE.
	string ctename;                  ///< User-given CTE name (informational only).
	bool union_all;                  ///< True → UNION ALL, false → UNION.
	vector<string> output_col_names; ///< LPTS-prefixed output names (e.g. ["t1_n"]) for parent nodes.

	AstRecursiveCteNode(TableIndex cte_table_index_p, string ctename_p, bool union_all_p,
	                    vector<string> output_col_names_p)
	    : cte_table_index(cte_table_index_p), ctename(std::move(ctename_p)), union_all(union_all_p),
	      output_col_names(std::move(output_col_names_p)) {
	}

	string ToString(int indent = 0) const override;
	string NodeType() const override {
		return "RecursiveCte";
	}
	vector<string> OutputColumnNames() const override {
		return output_col_names;
	}
};

/// DELIM_GET node: a duplicate-eliminated scan driven by a parent DELIM_JOIN.
/// In SQL: SELECT DISTINCT {source_col_names} FROM {left_cte}.
/// Has no children. The source CTE name is registered by the parent AstDelimJoinNode in Phase 2.
class AstDelimGetNode : public AstNode {
public:
	TableIndex table_index;          ///< Unique table index for this DELIM_GET.
	vector<string> cte_column_names; ///< Exposed column names (e.g. "tN_p_partkey").
	vector<string> source_col_names; ///< Column names to SELECT from the left CTE (e.g. "t3_p_partkey").

	AstDelimGetNode(TableIndex table_index_p, vector<string> cte_column_names_p, vector<string> source_col_names_p)
	    : table_index(table_index_p), cte_column_names(std::move(cte_column_names_p)),
	      source_col_names(std::move(source_col_names_p)) {
	}

	string ToString(int indent = 0) const override;
	string NodeType() const override {
		return "DelimGet";
	}
	vector<string> OutputColumnNames() const override {
		return cte_column_names;
	}
};

/// DELIM_JOIN node: a duplicate-eliminating join used to decorrelate subqueries.
/// children[0] = outer (left) subtree, children[1] = inner (right) subtree containing AstDelimGetNode(s).
/// In Phase 2, flattened as: left CTEs, then DELIM_GET CTEs (SELECT DISTINCT from left), then right CTEs, then JOIN.
class AstDelimJoinNode : public AstNode {
public:
	JoinType join_type;
	vector<string> conditions;              ///< Join conditions as strings.
	vector<string> cte_column_names;        ///< Output column names.
	vector<TableIndex> delim_table_indices; ///< table_indices of ALL AstDelimGetNodes in the right subtree.

	string mark_expression; ///< For MARK→LEFT conversion: "(rhs_key IS NOT NULL)" or empty.

	// For a 3-valued IN/ANY/ALL mark (NULL when the membership comparison is indeterminate): the
	// membership comparison's operand expressions and the null-safe correlation conditions. Empty for
	// 2-valued (EXISTS) marks. See AstBuilder::ExtractMarkComparison and JoinNode::ToQuery.
	string mark_lhs_key;
	string mark_rhs_key;
	vector<string> mark_correlation_conditions;
	/// See AstJoinNode::mark_membership_conditions — one indeterminate clause per membership comparison.
	vector<string> mark_membership_conditions;
	/// See AstJoinNode — per-membership pieces + equality flag for the AND-vs-OR mark rendering choice.
	vector<string> mark_membership_comparisons;
	vector<string> mark_membership_lhs;
	vector<string> mark_membership_rhs;
	bool mark_join_has_equality = false;

	AstDelimJoinNode(JoinType join_type_p, vector<string> conditions_p, vector<string> cte_column_names_p,
	                 vector<TableIndex> delim_table_indices_p, string mark_expression_p = "")
	    : join_type(join_type_p), conditions(std::move(conditions_p)), cte_column_names(std::move(cte_column_names_p)),
	      delim_table_indices(std::move(delim_table_indices_p)), mark_expression(std::move(mark_expression_p)) {
	}

	string ToString(int indent = 0) const override;
	string NodeType() const override {
		return "DelimJoin";
	}
	vector<string> OutputColumnNames() const override {
		return cte_column_names;
	}
};

/// Pretty-print the full AST tree starting from the given root node.
string PrintAst(const AstNode &root);

} // namespace duckdb
