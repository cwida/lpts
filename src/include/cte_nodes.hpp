#pragma once

#include "duckdb.hpp"
#include "duckdb/parser/tableref/at_clause.hpp"
#include "sql_dialect.hpp"

#include <optional>
#include <variant>

namespace duckdb {

// The flattener produces CTEs in dependency order. A structured SELECT can be
// folded into its consumer, while a bespoke SQL body keeps its own syntax.

struct SelectSource {
	string sql;
	bool is_cte = false;
};

struct SelectJoin {
	SelectSource right;
	JoinType type;
	string condition;
};

/// `select_exprs` is positionally aligned with the node's `cte_column_list` (its output names).
struct SelectParts {
	SelectParts() = default;
	SelectParts(const string &child_cte, const vector<string> &expressions)
	    : select_exprs(expressions), from {child_cte, true} {
	}

	bool distinct = false;
	string select_hint;          ///< Optional prefix emitted right after SELECT (e.g. Spark "/*+ BROADCAST(x) */ ").
	vector<string> select_exprs; ///< Raw SELECT expressions (no "AS"), aligned with cte_column_list.
	SelectSource from;           ///< Left source when a join is present.
	std::optional<SelectJoin> join;
	vector<string> additional_cte_reads; ///< Reads embedded in a source or scalar subquery.
	vector<string> where_conds;          ///< Raw WHERE conditions (parens added by the renderer).
	string group_by;                     ///< GROUP BY body, or empty.
	vector<string> having_conds;         ///< Raw HAVING conditions (parens added by the renderer).
	vector<string> order_items;          ///< ORDER BY items, or empty.
	string limit;                        ///< Rendered LIMIT expression, or empty.
	string offset;                       ///< Rendered OFFSET expression, or empty.
};

// A terminal statement consumes the last CTE. A SELECT restores visible output
// names and an INSERT emits its own target and conflict clause.
struct FinalReadNode {
	vector<string> final_column_list;
};

struct InsertNode {
	string target_table;
	OnConflictAction action_type;

	string ToQuery(const string &child_cte_name, SqlDialect dialect) const;
};

using RootNode = std::variant<FinalReadNode, InsertNode>;
using CteBody = std::variant<SelectParts, string>;

class CteNode {
public:
	virtual ~CteNode() = default;
	CteNode(const CteNode &) = delete;
	CteNode &operator=(const CteNode &) = delete;
	CteNode(size_t index, const string &operation, vector<string> columns)
	    : cte_name("t" + std::to_string(index) + "_" + operation), cte_column_list(std::move(columns)) {
	}

	virtual CteBody BuildBody(SqlDialect dialect) const = 0;
	/// Relation reads embedded in SQL that cannot be represented as typed SELECT sources.
	virtual vector<string> CteReads(SqlDialect) const {
		return {};
	}

	/// The name of the CTE (e.g. "t0_scan", "t1_filter").
	string cte_name;
	/// The "external" names of the CTE columns (the names ancestors use to reference them).
	vector<string> cte_column_list;
	/// True when this CTE is small enough to broadcast in Spark joins.
	bool spark_broadcast_hint = false;
	/// Preserve a LogicalMaterializedCTE boundary in dialects that support the hint.
	bool materialized = false;
	/// True when the plan this CTE completes ends in an aggregate, DISTINCT or window.
	bool ends_in_aggregate = false;
};

class GetNode : public CteNode {
	// Attributes.
	string catalog;
	vector<string> schema_path;
	string table_name;
	vector<string> table_filters;
	vector<string> column_names;
	string input_cte_name;
	idx_t table_function_output_count;
	bool is_cte_ref = false;

public:
	/// `_tf(...)` alias list in the table function's output order (empty = use projected column order).
	vector<string> table_function_alias;
	unique_ptr<AtClause> snapshot;
	/// Parallel to `column_names`: true where the entry is a raw SQL expression (struct field-extraction
	/// pushdown) emitted verbatim rather than quoted. Empty means "all plain identifiers".
	vector<bool> column_is_expression;
	~GetNode() override = default;
	vector<string> CteReads(SqlDialect dialect) const override;
	GetNode(size_t index, vector<string> cte_column_names, string source_cte, vector<string> column_names)
	    : GetNode(index, std::move(cte_column_names), "", {}, std::move(source_cte), {}, std::move(column_names)) {
		is_cte_ref = true;
	}
	// Constructor.
	explicit GetNode(const size_t index, vector<string> cte_column_names, string _catalog, vector<string> _schema_path,
	                 string _table_name, vector<string> _table_filters, vector<string> _column_names,
	                 string _input_cte_name = string(), idx_t _table_function_output_count = DConstants::INVALID_INDEX)
	    : CteNode(index, "scan", std::move(cte_column_names)), catalog(std::move(_catalog)),
	      schema_path(std::move(_schema_path)), table_name(std::move(_table_name)),
	      table_filters(std::move(_table_filters)), column_names(std::move(_column_names)),
	      input_cte_name(std::move(_input_cte_name)), table_function_output_count(_table_function_output_count) {
	}
	// Functions.
	CteBody BuildBody(SqlDialect dialect) const override;
};

/// Pipeline operators and fused blocks already have their final clauses at flatten time.
class SelectCte : public CteNode {
public:
	SelectParts parts;

	SelectCte(size_t index, const string &operation, vector<string> columns)
	    : CteNode(index, operation, std::move(columns)) {
	}

	// Pass-through operators must project the precise output columns after COLUMN_LIFETIME pruning.
	SelectCte(size_t index, const string &operation, vector<string> columns, const string &child)
	    : CteNode(index, operation, std::move(columns)), parts(child, cte_column_list) {
	}

	CteBody BuildBody(SqlDialect) const override {
		return parts;
	}
};

class ProjectNode : public CteNode {
	// Attributes.
	string child_cte_name;
	vector<string> column_names;

public:
	~ProjectNode() override = default;
	vector<string> CteReads(SqlDialect dialect) const override;
	// Constructor.
	ProjectNode(const size_t index, vector<string> cte_column_names, string _child_cte_name,
	            vector<string> _column_names)
	    : CteNode(index, "projection", std::move(cte_column_names)), child_cte_name(std::move(_child_cte_name)),
	      column_names(std::move(_column_names)) {
	}
	// Functions.
	CteBody BuildBody(SqlDialect dialect) const override;
};

class JoinNode : public CteNode {
	// Attributes.
	string left_cte_name, right_cte_name;
	JoinType join_type;
	vector<string> join_conditions;
	vector<string> select_expressions;
	string mark_expression; ///< For MARK→LEFT conversion: computed boolean column expression.
	bool is_asof;

public:
	/// MARK join membership-comparison key expressions + null-safe correlation conditions, used to build
	/// the 3-valued mark (see BuildBody).
	string mark_lhs_key;
	string mark_rhs_key;
	vector<string> mark_correlation_conditions;
	/// One indeterminate clause per NULL-propagating membership comparison (see BuildBody / the AST field).
	vector<string> mark_membership_conditions;
	/// Per-membership pieces + equality flag for the AND-vs-OR mark rendering choice (see AstJoinNode).
	vector<string> mark_membership_comparisons;
	vector<string> mark_membership_lhs;
	vector<string> mark_membership_rhs;
	bool mark_join_has_equality = false;
	bool native_mark_syntax_supported = true;
	bool is_delim_join = false;
	bool OpensSubqueryScope() const {
		return is_delim_join || join_type == JoinType::SINGLE || !mark_expression.empty();
	}
	~JoinNode() override = default;
	vector<string> CteReads(SqlDialect dialect) const override;
	// Constructor.
	JoinNode(const size_t index, vector<string> cte_column_names, string _left_cte_name, string _right_cte_name,
	         JoinType _join_type, vector<string> _join_conditions, string _mark_expression = "", bool _is_asof = false,
	         bool _broadcast_left = false, bool _broadcast_right = false, vector<string> _select_expressions = {})
	    : CteNode(index, "join", std::move(cte_column_names)), left_cte_name(std::move(_left_cte_name)),
	      right_cte_name(std::move(_right_cte_name)), join_type(_join_type),
	      join_conditions(std::move(_join_conditions)), select_expressions(std::move(_select_expressions)),
	      mark_expression(std::move(_mark_expression)), is_asof(_is_asof), broadcast_left(_broadcast_left),
	      broadcast_right(_broadcast_right) {
	}
	// Functions.
	CteBody BuildBody(SqlDialect dialect) const override;

private:
	/// Spark "/*+ BROADCAST(...) */ " prefix for the enclosing SELECT, or "" when not applicable.
	/// Emitted only for the SPARK dialect on openivm-delta join build sides (broadcast_left/right).
	string SparkBroadcastHint(SqlDialect dialect) const;
	bool UsesNativeMark(SqlDialect dialect) const;
	bool UsesDisjunctiveMembership() const;

	bool broadcast_left;
	bool broadcast_right;
};

class PositionalJoinNode : public CteNode {
	string left_cte_name, right_cte_name;

public:
	~PositionalJoinNode() override = default;
	PositionalJoinNode(const size_t index, vector<string> cte_column_names, string _left_cte_name,
	                   string _right_cte_name)
	    : CteNode(index, "positional_join", std::move(cte_column_names)), left_cte_name(std::move(_left_cte_name)),
	      right_cte_name(std::move(_right_cte_name)) {
	}
	CteBody BuildBody(SqlDialect dialect) const override;
	vector<string> CteReads(SqlDialect dialect) const override;
};

class UnionNode : public CteNode {
public:
	struct Branch {
		string cte_name;
		vector<string> columns;

		SelectParts BuildSelectParts(idx_t arity) const;
	};

private:
	vector<Branch> branches;
	const bool is_union_all;

public:
	~UnionNode() override = default;
	UnionNode(const size_t index, vector<string> cte_column_names, vector<Branch> branches, const bool union_all)
	    : CteNode(index, "union", std::move(cte_column_names)), branches(std::move(branches)), is_union_all(union_all) {
	}
	const vector<Branch> &Branches() const {
		return branches;
	}
	bool IsUnionAll() const {
		return is_union_all;
	}
	CteBody BuildBody(SqlDialect dialect) const override;
	vector<string> CteReads(SqlDialect dialect) const override;
};

class CteSetOperationNode : public CteNode {
	string left_cte_name;
	string right_cte_name;
	string op_name;
	vector<string> left_select_columns;
	vector<string> right_select_columns;
	vector<string> output_collations;
	const bool is_all;

public:
	~CteSetOperationNode() override = default;
	CteSetOperationNode(const size_t index, vector<string> cte_column_names, string _left_cte_name,
	                    string _right_cte_name, string _op_name, vector<string> _left_select_columns,
	                    vector<string> _right_select_columns, vector<string> _output_collations, const bool all)
	    : CteNode(index, "setop", std::move(cte_column_names)), left_cte_name(std::move(_left_cte_name)),
	      right_cte_name(std::move(_right_cte_name)), op_name(std::move(_op_name)),
	      left_select_columns(std::move(_left_select_columns)), right_select_columns(std::move(_right_select_columns)),
	      output_collations(std::move(_output_collations)), is_all(all) {
	}
	CteBody BuildBody(SqlDialect dialect) const override;
	vector<string> CteReads(SqlDialect dialect) const override;
};

/// DISTINCT node — wraps the child CTE with SELECT DISTINCT, or, for DISTINCT ON, a row_number() filter.
class DistinctNode : public CteNode {
	string child_cte_name;

public:
	/// DISTINCT ON (distinct_on_targets) keeping one row per group, ordered by distinct_on_orders.
	bool is_distinct_on = false;
	vector<string> distinct_on_targets;
	vector<string> distinct_on_orders;

	~DistinctNode() override = default;
	vector<string> CteReads(SqlDialect dialect) const override;
	DistinctNode(const size_t index, vector<string> cte_column_names, string _child_cte_name)
	    : CteNode(index, "distinct", std::move(cte_column_names)), child_cte_name(std::move(_child_cte_name)) {
	}
	CteBody BuildBody(SqlDialect dialect) const override;
};

/// DELIM_GET node — SELECT DISTINCT of correlated columns from the outer query CTE.
/// Generated as part of DELIM_JOIN decorrelation. Produces distinct correlation key values
/// that are fed into the inner subquery, enabling a non-correlated join.
class DelimGetNode : public CteNode {
	string source_cte_name;     ///< The left-side (outer) CTE to SELECT DISTINCT from.
	vector<string> source_cols; ///< Column names to project from source_cte (e.g. "t3_p_partkey").

public:
	~DelimGetNode() override = default;
	vector<string> CteReads(SqlDialect dialect) const override;
	DelimGetNode(const size_t index, vector<string> cte_column_names, string _source_cte_name,
	             vector<string> _source_cols)
	    : CteNode(index, "scan", std::move(cte_column_names)), source_cte_name(std::move(_source_cte_name)),
	      source_cols(std::move(_source_cols)) {
	}
	CteBody BuildBody(SqlDialect dialect) const override;
};

/// Recursive CTE node — WITH RECURSIVE body definition.
/// The body combines an anchor SELECT (reading from anchor_cte_name) with the
/// recursive step (expressed as inline SQL) using UNION [ALL].
/// cte_column_list holds the user-visible column names for the CTE header, e.g. (n).
class RecursiveCteNode : public CteNode {
	string anchor_cte_name;     ///< The flat CTE that holds the anchor result.
	vector<string> anchor_cols; ///< LPTS column names to SELECT from the anchor CTE.
	string recursive_step_sql;  ///< Inline SQL for the recursive step.
	vector<string> recursive_reads;
	bool union_all;

public:
	~RecursiveCteNode() override = default;
	RecursiveCteNode(const size_t index, vector<string> stripped_cols, string _anchor_cte_name,
	                 vector<string> _anchor_cols, string _recursive_step_sql, vector<string> _recursive_reads,
	                 bool _union_all)
	    : CteNode(index, "recursive_cte", std::move(stripped_cols)), anchor_cte_name(std::move(_anchor_cte_name)),
	      anchor_cols(std::move(_anchor_cols)), recursive_step_sql(std::move(_recursive_step_sql)),
	      recursive_reads(std::move(_recursive_reads)), union_all(_union_all) {
	}
	CteBody BuildBody(SqlDialect dialect) const override;
	vector<string> CteReads(SqlDialect dialect) const override;
};

enum class CteLayout : uint8_t { FLAT, SCOPED };

/// The CTEs of a dependency-ordered list that head a repeated subplan CteList::ToQuery shares: every
/// occurrence of a CTE that repeats an earlier one (or is repeated by a later one) and is not read by
/// another shared repeat. With `aggregates_only`, only CTEs that end in an aggregate count.
unordered_set<const CteNode *> FindSharedCteHeads(const vector<unique_ptr<CteNode>> &nodes, SqlDialect dialect,
                                                  bool aggregates_only);

/// Verify the nesting of the complete DuckDB statement before replanning it.
void CheckLptsSqlNesting(const string &sql);
/// Verify parsed expression depth before binding, and optionally WITH scopes and CTE dependencies.
void CheckLptsParsedQueryDepth(SQLStatement &statement, bool check_cte_depth);

/// The complete CTE list: an ordered list of CTE nodes + one final (root) node.
/// Calling ToQuery() serializes the whole thing into a single SQL string.
class CteList {
	// Attributes.
	vector<unique_ptr<CteNode>> nodes; ///< Ordered list of CTEs (leaf-to-root).
	RootNode final_node;               ///< The closing statement (SELECT or INSERT).
	bool has_recursive_cte;            ///< True if any node is a RecursiveCteNode.
	SqlDialect dialect;                ///< Dialect for the complete statement.
	bool plan_is_repeatable;           ///< DuckDB proved the complete source plan repeatable.
	bool share_repeated_aggregates;    ///< Share only the repeated CTEs that end in an aggregate.

public:
	// Constructor.
	CteList(vector<unique_ptr<CteNode>> _nodes, RootNode _final_node, bool _has_recursive_cte = false,
	        SqlDialect _dialect = SqlDialect::DUCKDB, bool _plan_is_repeatable = false,
	        bool _share_repeated_aggregates = false)
	    : nodes(std::move(_nodes)), final_node(std::move(_final_node)), has_recursive_cte(_has_recursive_cte),
	      dialect(_dialect), plan_is_repeatable(_plan_is_repeatable),
	      share_repeated_aggregates(_share_repeated_aggregates) {
	}
	/// Serialize the CTE list into a SQL query string.
	/// The legacy use_newlines argument is retained for callers. All layouts are pretty-printed.
	/// If `output_names` is provided, use them for the final SELECT column aliases
	/// (overriding the default CTE-derived names).
	/// SCOPED places DuckDB blocks inside UNION ALL and decorrelated subquery scopes.
	string ToQuery(bool use_newlines, const vector<string> &output_names = {}, CteLayout layout = CteLayout::FLAT);
};

} // namespace duckdb
