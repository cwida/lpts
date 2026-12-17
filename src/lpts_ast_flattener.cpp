#include "lpts_pipeline.hpp"
#include "lpts_helpers.hpp"
#include "lpts_debug.hpp"

namespace duckdb {

//==============================================================================
// AstFlattener — Phase 2 helper
//
// Walks the AST in post-order and produces an ordered CteList. Names are assigned
// using a monotonically increasing counter, in the form t{N}_{operator}
// (t0_scan, t1_filter, t2_projection, t3_block, ...).
//==============================================================================
class AstFlattener {
private:
	size_t node_count = 0;
	vector<unique_ptr<CteNode>> cte_nodes;
	SqlDialect dialect;             // Controls dialect-specific SQL rendering.
	bool emit_spark_hints;          // Emits optimizer hints for Spark when the plan shape is known.
	bool merge_pipeline = true;     // Fuse single-child pipeline chains into one flat SELECT.
	bool has_recursive_cte = false; // True when a RecursiveCteNode has been pushed.

	/// Maps LogicalMaterializedCTE::table_index → (lpts_cte_name, lpts_cte_column_list)
	/// of the last CTE generated for the body. Populated when flattening AstMaterializedCteNode;
	/// consumed when flattening AstCteRefNode.
	/// For RecursiveCteNode: stores {recursive_cte_name, stripped_col_names} so that
	/// self-referencing CteRef nodes inside the recursive step resolve to the recursive CTE.
	unordered_map<TableIndex, pair<string, vector<string>>> cte_index_to_body_info;

	/// Maps AstDelimGetNode::table_index → name of the outer left CTE to SELECT DISTINCT from.
	/// Populated when flattening AstDelimJoinNode (before the right subtree); consumed by AstDelimGetNode.
	unordered_map<TableIndex, string> delim_get_source_cte;

	/// Heads of the repeated subplans the CTE list shares. Pipeline fusion stops below their consumer,
	/// so every copy of the subplan becomes the same CTE whatever its consumer fuses with.
	unordered_set<const AstNode *> shared_subplan_heads;
	/// When set, records the operator each CTE completes.
	unordered_map<const CteNode *, const AstNode *> *cte_operators = nullptr;

	static string InlineJoinKeyword(JoinType join_type, const string &context) {
		switch (join_type) {
		case JoinType::INNER:
			return "INNER";
		case JoinType::LEFT:
			return "LEFT";
		case JoinType::RIGHT:
			return "RIGHT";
		case JoinType::OUTER:
			return "FULL OUTER";
		case JoinType::SEMI:
			return "SEMI";
		case JoinType::ANTI:
			return "ANTI";
		case JoinType::SINGLE:
			return "LEFT";
		case JoinType::RIGHT_SEMI:
		case JoinType::RIGHT_ANTI:
			return "";
		default:
			throw NotImplementedException(
			    "LPTS_UNSUPPORTED_RECURSIVE_STEP: %s type %s not supported in recursive CTE step", context,
			    EnumUtil::ToString(join_type));
		}
	}

	static bool IsOpenIvmDeltaTable(const string &table_name) {
		return table_name.rfind("openivm_delta_", 0) == 0;
	}

	// True if `s` is a single unquoted SQL identifier (letters/digits/underscore only).
	static bool IsSimpleColumnToken(const string &s) {
		if (s.empty()) {
			return false;
		}
		for (char c : s) {
			const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
			if (!ok) {
				return false;
			}
		}
		return true;
	}

	static bool IsBareUnsignedInteger(const string &sql) {
		return !sql.empty() && sql.find_first_not_of("0123456789") == string::npos;
	}

	static bool IsQualifiedColumnToken(const string &s) {
		if (s.empty() || s.find('.') == string::npos) {
			return false;
		}
		for (char c : s) {
			const bool ok =
			    (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '.';
			if (!ok) {
				return false;
			}
		}
		return true;
	}

	static bool ColumnListContains(const vector<string> &cols, const string &name) {
		for (const auto &c : cols) {
			if (StringUtil::CIEquals(c, name)) {
				return true;
			}
		}
		return false;
	}

	// Qualify a simple "(LHS <op> RHS)" join condition whose operand column name is ambiguous
	// (i.e. the same bare identifier is exposed by BOTH the left and right child CTEs) with the
	// owning side's CTE name. This is required after the identity-projection-skip optimization,
	// which can map a decorrelated subquery's correlated column back to the *outer* column's
	// unique name — so a self-referential ANTI/SEMI join emits "(x IS NOT DISTINCT FROM x)" that
	// the binder rejects as ambiguous. DuckDB's comparison-join invariant guarantees the left
	// operand references the left child and the right operand the right child, so we can qualify
	// LHS with left_cte and RHS with right_cte. Only ambiguous operands are touched; unambiguous
	// conditions (the common case) are returned unchanged so no other emission is affected.
	static string QualifyAmbiguousJoinCondition(const string &cond, const vector<string> &left_cols,
	                                            const vector<string> &right_cols, const string &left_cte,
	                                            const string &right_cte) {
		if (cond.size() < 3 || cond.front() != '(' || cond.back() != ')') {
			return cond;
		}
		const string inner = cond.substr(1, cond.size() - 2);
		// Only handle a single simple comparison — bail on any nesting/function call.
		if (inner.find('(') != string::npos || inner.find(')') != string::npos) {
			return cond;
		}
		static const char *const kOps[] = {" IS NOT DISTINCT FROM ",
		                                   " IS DISTINCT FROM ",
		                                   " <=> ",
		                                   " >= ",
		                                   " <= ",
		                                   " <> ",
		                                   " != ",
		                                   " = ",
		                                   " > ",
		                                   " < "};
		const string inner_lower = StringUtil::Lower(inner);
		for (const char *op : kOps) {
			const string op_lower = StringUtil::Lower(op);
			const auto pos = inner_lower.find(op_lower);
			if (pos == string::npos) {
				continue;
			}
			string lhs = inner.substr(0, pos);
			string rhs = inner.substr(pos + op_lower.size());
			StringUtil::Trim(lhs);
			StringUtil::Trim(rhs);
			const bool lhs_simple = IsSimpleColumnToken(lhs);
			const bool rhs_simple = IsSimpleColumnToken(rhs);
			const bool lhs_qualified = IsQualifiedColumnToken(lhs);
			const bool rhs_qualified = IsQualifiedColumnToken(rhs);
			if ((!lhs_simple && !lhs_qualified) || (!rhs_simple && !rhs_qualified)) {
				return cond;
			}
			const bool lhs_ambiguous =
			    lhs_simple && ColumnListContains(left_cols, lhs) && ColumnListContains(right_cols, lhs);
			const bool rhs_ambiguous =
			    rhs_simple && ColumnListContains(left_cols, rhs) && ColumnListContains(right_cols, rhs);
			if (!lhs_ambiguous && !rhs_ambiguous) {
				return cond;
			}
			string lhs_out = lhs_ambiguous ? left_cte + "." + lhs : lhs;
			string rhs_out = rhs_ambiguous ? right_cte + "." + rhs : rhs;
			return "(" + lhs_out + string(op) + rhs_out + ")";
		}
		return cond;
	}

	static vector<string> QualifyAmbiguousJoinConditions(const vector<string> &conditions,
	                                                     const vector<string> &left_cols,
	                                                     const vector<string> &right_cols, const string &left_cte,
	                                                     const string &right_cte) {
		vector<string> out;
		out.reserve(conditions.size());
		for (const auto &cond : conditions) {
			out.push_back(QualifyAmbiguousJoinCondition(cond, left_cols, right_cols, left_cte, right_cte));
		}
		return out;
	}

	static void AppendQualifiedColumns(const vector<string> &columns, const string &cte_name, vector<string> &out) {
		for (const auto &column : columns) {
			out.push_back(cte_name + "." + column);
		}
	}

	static vector<string>
	BuildQualifiedDefaultJoinSelectExpressions(JoinType join_type, const vector<vector<string>> &children_column_lists,
	                                           const vector<string> &children_names, idx_t expected_count) {
		if (children_column_lists.size() != 2 || children_names.size() != 2) {
			return {};
		}
		vector<string> result;
		if (join_type == JoinType::RIGHT_SEMI || join_type == JoinType::RIGHT_ANTI) {
			AppendQualifiedColumns(children_column_lists[1], children_names[1], result);
		} else {
			AppendQualifiedColumns(children_column_lists[0], children_names[0], result);
			if (join_type != JoinType::SEMI && join_type != JoinType::ANTI) {
				AppendQualifiedColumns(children_column_lists[1], children_names[1], result);
			}
		}
		return result.size() == expected_count ? result : vector<string>();
	}

	static vector<string> QualifySimpleJoinSelectExpressions(const vector<string> &expressions,
	                                                         const vector<string> &left_cols,
	                                                         const vector<string> &right_cols, const string &left_cte,
	                                                         const string &right_cte) {
		vector<string> result;
		result.reserve(expressions.size());
		for (const auto &expr : expressions) {
			if (!IsSimpleColumnToken(expr)) {
				result.push_back(expr);
			} else if (ColumnListContains(left_cols, expr)) {
				result.push_back(left_cte + "." + expr);
			} else if (ColumnListContains(right_cols, expr)) {
				result.push_back(right_cte + "." + expr);
			} else {
				result.push_back(expr);
			}
		}
		return result;
	}

	static string InlineJoinSql(JoinType join_type, vector<string> select_cols, const string &left_sql,
	                            const string &right_sql, const vector<string> &conditions,
	                            const string &mark_expression, const string &context) {
		if (!mark_expression.empty() && !select_cols.empty()) {
			select_cols.back() = mark_expression + " AS " + select_cols.back();
		}
		string sql;
		if (join_type == JoinType::RIGHT_SEMI || join_type == JoinType::RIGHT_ANTI) {
			sql = "SELECT " + VecToSeparatedList(select_cols) + " FROM (" + right_sql + ") " +
			      (join_type == JoinType::RIGHT_SEMI ? "SEMI" : "ANTI") + " JOIN (" + left_sql + ")";
		} else {
			sql = "SELECT " + VecToSeparatedList(select_cols) + " FROM (" + left_sql + ") " +
			      InlineJoinKeyword(join_type, context) + " JOIN (" + right_sql + ")";
		}
		if (!conditions.empty()) {
			sql += " ON " + VecToSeparatedList(conditions, " AND ");
		} else {
			sql += " ON TRUE";
		}
		return sql;
	}

	static vector<string> AliasInlineSelectExpressions(const vector<string> &expressions, const vector<string> &names) {
		if (expressions.empty()) {
			return names;
		}
		vector<string> result;
		result.reserve(expressions.size());
		for (idx_t i = 0; i < expressions.size(); i++) {
			if (i < names.size() && expressions[i] != names[i]) {
				result.push_back(expressions[i] + " AS " + names[i]);
			} else {
				result.push_back(expressions[i]);
			}
		}
		return result;
	}

	//--------------------------------------------------------------------------
	// AstToInlineSQL: generate inline (non-CTE) SQL for a subtree.
	//
	// Used for the recursive step of WITH RECURSIVE: the recursive step may
	// contain self-referencing CteRef nodes that would create forward references
	// if expressed as flat CTEs. Instead, the entire step is serialized as a
	// nested subquery with all column aliases expressed inline.
	//--------------------------------------------------------------------------
	struct InlineStep {
		std::map<TableIndex, string> delim_sources;
		vector<string> cte_reads;
	};

	string AstToInlineSQL(const AstNode &ast_node, InlineStep &step) {
		const string &type = ast_node.NodeType();
		if (type == "MaterializedCte") {
			const auto &mat = static_cast<const AstMaterializedCteNode &>(ast_node);
			D_ASSERT(ast_node.children.size() == 2);
			const string body_sql = AstToInlineSQL(*ast_node.children[0], step);
			const auto body_columns = ast_node.children[0]->OutputColumnNames();
			const string local_name = "__lpts_step_cte_" + std::to_string(mat.cte_table_index.index);
			auto previous = cte_index_to_body_info.find(mat.cte_table_index);
			const bool had_previous = previous != cte_index_to_body_info.end();
			pair<string, vector<string>> saved;
			if (had_previous) {
				saved = previous->second;
			}
			cte_index_to_body_info[mat.cte_table_index] = {local_name, body_columns};
			const string outer_sql = AstToInlineSQL(*ast_node.children[1], step);
			if (had_previous) {
				cte_index_to_body_info[mat.cte_table_index] = std::move(saved);
			} else {
				cte_index_to_body_info.erase(mat.cte_table_index);
			}
			return "WITH " + local_name + " (" + VecToSeparatedList(body_columns) + ") AS " +
			       (mat.force_materialization ? "MATERIALIZED " : "") + "(" + body_sql + ") SELECT * FROM (" +
			       outer_sql + ")";
		}

		if (type == "Get") {
			const AstGetNode &get = static_cast<const AstGetNode &>(ast_node);
			string sql = "SELECT ";
			if (get.column_names.empty()) {
				sql += "*";
			} else {
				for (size_t i = 0; i < get.column_names.size(); i++) {
					if (i > 0) {
						sql += ", ";
					}
					const bool is_expr = i < get.column_is_expression.size() && get.column_is_expression[i];
					string source_col = (get.table_name == "(SELECT 1)" || is_expr)
					                        ? get.column_names[i]
					                        : DialectQuoteIdent(get.column_names[i], dialect);
					sql += source_col + " AS " + get.cte_column_names[i];
				}
			}
			sql += " FROM ";
			if (!get.catalog.empty()) {
				sql += DialectQualifiedTableName(get.catalog, get.schema_path, get.table_name, dialect) +
				       RenderSnapshotSuffix(get.snapshot.get(), dialect);
			} else if (get.snapshot) {
				sql += DialectQuoteIdent(get.table_name, dialect) + RenderSnapshotSuffix(get.snapshot.get(), dialect);
			} else {
				// An in-out (lateral) table function has the delim/correlation source as its AST child:
				// inline it as the left comma-join input (mirrors GetNode's input_cte_name handling).
				if (!ast_node.children.empty()) {
					sql += "(" + AstToInlineSQL(*ast_node.children[0], step) + "), ";
				}
				sql += get.table_name;
				if (get.table_name.find('(') != string::npos && get.table_name != "(SELECT 1)" &&
				    !get.column_names.empty() && get.table_name.find("ducklake_table_") == string::npos) {
					vector<string> table_function_columns;
					if (!get.table_function_alias.empty()) {
						// Output-ordered alias (same as GetNode::BuildBody): names every output position, so
						// filter-only and function-derived columns (e.g. hive partition keys) stay correct.
						for (const string &name : get.table_function_alias) {
							table_function_columns.push_back(DialectQuoteIdent(name, dialect));
						}
					} else {
						idx_t alias_count = get.table_function_output_count == DConstants::INVALID_INDEX
						                        ? get.column_names.size()
						                        : get.table_function_output_count;
						for (idx_t i = 0; i < alias_count && i < get.column_names.size(); i++) {
							table_function_columns.push_back(DialectQuoteIdent(get.column_names[i], dialect));
						}
					}
					sql += " _tf(" + VecToSeparatedList(table_function_columns) + ")";
				}
			}
			if (!get.table_filters.empty()) {
				sql += " WHERE " + VecToSeparatedList(get.table_filters, " AND ");
			}
			return sql;
		}

		if (type == "CteRef") {
			// Self-reference (cte_index = rec CTE table_index) or reference to a flat CTE.
			const AstCteRefNode &cte_ref = static_cast<const AstCteRefNode &>(ast_node);
			auto it = cte_index_to_body_info.find(cte_ref.cte_table_index);
			if (it == cte_index_to_body_info.end()) {
				throw InternalException("AstToInlineSQL: CteRef references unknown CTE index %llu",
				                        (unsigned long long)cte_ref.cte_table_index.index);
			}
			const string &src_name = it->second.first;
			step.cte_reads.push_back(src_name);
			const vector<string> &src_cols = it->second.second;
			string sql = "SELECT ";
			for (size_t i = 0; i < src_cols.size(); i++) {
				if (i > 0) {
					sql += ", ";
				}
				// The source columns are user-facing (stripped) names — quote reserved words.
				sql += QuoteIdentifier(src_cols[i]) + " AS " + cte_ref.cte_column_names[i];
			}
			return sql + " FROM " + src_name;
		}

		if (type == "Filter") {
			const AstFilterNode &filter = static_cast<const AstFilterNode &>(ast_node);
			D_ASSERT(ast_node.children.size() == 1);
			// Honor a COLUMN_LIFETIME projection_map: select only the kept child columns instead of
			// SELECT *, so pruned columns don't leak out of an inlined filter subtree.
			string select_list = "*";
			if (!filter.projection_map.empty()) {
				auto child_cols = ast_node.children[0]->OutputColumnNames();
				vector<string> pruned;
				pruned.reserve(filter.projection_map.size());
				for (auto idx : filter.projection_map) {
					pruned.push_back(child_cols[idx.GetIndex()]);
				}
				select_list = VecToSeparatedList(pruned);
			}
			string sql = "SELECT " + select_list + " FROM (" + AstToInlineSQL(*ast_node.children[0], step) + ")";
			if (!filter.conditions.empty()) {
				sql += " WHERE ";
				for (size_t i = 0; i < filter.conditions.size(); i++) {
					if (i > 0) {
						sql += " AND ";
					}
					sql += "(" + filter.conditions[i] + ")";
				}
			}
			return sql;
		}

		if (type == "Project") {
			const AstProjectNode &proj = static_cast<const AstProjectNode &>(ast_node);
			D_ASSERT(ast_node.children.size() == 1);
			string sql = "SELECT ";
			for (size_t i = 0; i < proj.expressions.size(); i++) {
				if (i > 0) {
					sql += ", ";
				}
				sql += proj.expressions[i] + " AS " + proj.cte_column_names[i];
			}
			return sql + " FROM (" + AstToInlineSQL(*ast_node.children[0], step) + ")";
		}

		if (type == "Join") {
			const AstJoinNode &join = static_cast<const AstJoinNode &>(ast_node);
			D_ASSERT(ast_node.children.size() == 2);
			string left_sql = AstToInlineSQL(*ast_node.children[0], step);
			string right_sql = AstToInlineSQL(*ast_node.children[1], step);
			if (join.is_asof) {
				if (join.join_type != JoinType::INNER && join.join_type != JoinType::LEFT) {
					throw NotImplementedException(
					    "LPTS_UNSUPPORTED_RECURSIVE_STEP: ASOF JOIN type %s is not supported in a recursive CTE step",
					    EnumUtil::ToString(join.join_type));
				}
				string join_kw = join.join_type == JoinType::LEFT ? "ASOF LEFT JOIN" : "ASOF JOIN";
				auto select_cols = AliasInlineSelectExpressions(join.select_expressions, join.cte_column_names);
				string sql = "SELECT " + VecToSeparatedList(select_cols) + " FROM (" + left_sql + ") " + join_kw +
				             " (" + right_sql + ")";
				if (!join.conditions.empty()) {
					sql += " ON " + VecToSeparatedList(join.conditions, " AND ");
				}
				return sql;
			}
			return InlineJoinSql(join.join_type,
			                     AliasInlineSelectExpressions(join.select_expressions, join.cte_column_names), left_sql,
			                     right_sql, join.conditions, join.mark_expression, "JOIN");
		}

		if (type == "PositionalJoin") {
			const AstPositionalJoinNode &join = static_cast<const AstPositionalJoinNode &>(ast_node);
			D_ASSERT(ast_node.children.size() == 2);
			string left_sql = AstToInlineSQL(*ast_node.children[0], step);
			string right_sql = AstToInlineSQL(*ast_node.children[1], step);
			return "SELECT " + VecToSeparatedList(join.cte_column_names) + " FROM (" + left_sql +
			       ") POSITIONAL JOIN (" + right_sql + ")";
		}

		if (type == "Sample") {
			const AstSampleNode &sample = static_cast<const AstSampleNode &>(ast_node);
			D_ASSERT(ast_node.children.size() == 1);
			return "SELECT " + VecToSeparatedList(sample.cte_column_names) + " FROM (" +
			       AstToInlineSQL(*ast_node.children[0], step) + ") USING SAMPLE " + sample.sample_clause;
		}

		if (type == "DelimJoin") {
			const AstDelimJoinNode &join = static_cast<const AstDelimJoinNode &>(ast_node);
			D_ASSERT(ast_node.children.size() == 2);
			string left_sql = AstToInlineSQL(*ast_node.children[0], step);

			std::map<TableIndex, string> saved_sources;
			for (const TableIndex table_index : join.delim_table_indices) {
				auto existing = step.delim_sources.find(table_index);
				if (existing != step.delim_sources.end()) {
					saved_sources[table_index] = existing->second;
				}
				step.delim_sources[table_index] = left_sql;
			}
			string right_sql = AstToInlineSQL(*ast_node.children[1], step);
			for (const TableIndex table_index : join.delim_table_indices) {
				auto saved = saved_sources.find(table_index);
				if (saved != saved_sources.end()) {
					step.delim_sources[table_index] = saved->second;
				} else {
					step.delim_sources.erase(table_index);
				}
			}

			return InlineJoinSql(join.join_type, join.cte_column_names, left_sql, right_sql, join.conditions,
			                     join.mark_expression, "DELIM_JOIN");
		}

		if (type == "DelimGet") {
			const AstDelimGetNode &delim_get = static_cast<const AstDelimGetNode &>(ast_node);
			auto it = step.delim_sources.find(delim_get.table_index);
			if (it == step.delim_sources.end()) {
				throw NotImplementedException(
				    "LPTS_UNSUPPORTED_RECURSIVE_STEP: DelimGet table_index=%llu has no inline DELIM_JOIN source",
				    (unsigned long long)delim_get.table_index.index);
			}
			string sql = "SELECT DISTINCT ";
			for (size_t i = 0; i < delim_get.source_col_names.size(); i++) {
				if (i > 0) {
					sql += ", ";
				}
				sql += delim_get.source_col_names[i] + " AS " + delim_get.cte_column_names[i];
			}
			return sql + " FROM (" + it->second + ")";
		}

		if (type == "Aggregate") {
			const AstAggregateNode &agg = static_cast<const AstAggregateNode &>(ast_node);
			D_ASSERT(ast_node.children.size() == 1);
			string sql = "SELECT ";
			vector<string> select_items;
			for (size_t i = 0; i < agg.group_by_columns.size(); i++) {
				select_items.push_back(agg.group_by_columns[i] + " AS " + agg.cte_column_names[i]);
			}
			for (size_t i = 0; i < agg.aggregate_expressions.size(); i++) {
				select_items.push_back(agg.aggregate_expressions[i] + " AS " +
				                       agg.cte_column_names[agg.group_by_columns.size() + i]);
			}
			sql += VecToSeparatedList(select_items);
			sql += " FROM (" + AstToInlineSQL(*ast_node.children[0], step) + ")";
			if (!agg.group_by_clause.empty()) {
				sql += " GROUP BY " + agg.group_by_clause;
			}
			return sql;
		}

		if (type == "Distinct") {
			D_ASSERT(ast_node.children.size() == 1);
			const AstDistinctNode &d = static_cast<const AstDistinctNode &>(ast_node);
			const auto &cols =
			    d.cte_column_names.empty() ? ast_node.children[0]->OutputColumnNames() : d.cte_column_names;
			const string child_sql = "(" + AstToInlineSQL(*ast_node.children[0], step) + ")";
			if (d.is_distinct_on && !d.distinct_on_targets.empty()) {
				return BuildDistinctOnQuery(cols, d.distinct_on_targets, d.distinct_on_orders, child_sql);
			}
			return "SELECT DISTINCT " + VecToSeparatedList(cols) + " FROM " + child_sql;
		}

		if (type == "Order") {
			const AstOrderNode &o = static_cast<const AstOrderNode &>(ast_node);
			D_ASSERT(ast_node.children.size() == 1);
			string sql = "SELECT * FROM (" + AstToInlineSQL(*ast_node.children[0], step) + ")";
			if (!o.order_items.empty()) {
				sql += " ORDER BY " + VecToSeparatedList(o.order_items);
			}
			return sql;
		}

		if (type == "Limit") {
			const AstLimitNode &l = static_cast<const AstLimitNode &>(ast_node);
			D_ASSERT(ast_node.children.size() == 1);
			string sql = "SELECT * FROM (" + AstToInlineSQL(*ast_node.children[0], step) + ")";
			if (!l.limit_str.empty()) {
				sql += " LIMIT " + l.limit_str + (l.is_percentage ? " %" : "");
			}
			if (!l.offset_str.empty()) {
				sql += " OFFSET " + l.offset_str;
			}
			return sql;
		}

		if (type == "TopN") {
			const AstTopNNode &topn = static_cast<const AstTopNNode &>(ast_node);
			D_ASSERT(ast_node.children.size() == 1);
			string sql = "SELECT * FROM (" + AstToInlineSQL(*ast_node.children[0], step) + ")";
			if (!topn.order_items.empty()) {
				sql += " ORDER BY " + VecToSeparatedList(topn.order_items);
			}
			sql += " LIMIT " + std::to_string(topn.limit);
			if (topn.offset > 0) {
				sql += " OFFSET " + std::to_string(topn.offset);
			}
			return sql;
		}

		if (type == "Union") {
			const AstUnionNode &u = static_cast<const AstUnionNode &>(ast_node);
			if (ast_node.children.empty()) {
				throw InternalException("LPTS UNION: missing input");
			}
			if (ast_node.children.size() == 1) {
				const auto child_columns = ast_node.children[0]->OutputColumnNames();
				if (child_columns.size() < u.cte_column_names.size()) {
					throw InternalException("LPTS UNION: single input has fewer columns than output");
				}
				vector<string> select_items;
				for (idx_t i = 0; i < u.cte_column_names.size(); i++) {
					select_items.push_back(DialectQuoteIdent(child_columns[i], dialect) + " AS " +
					                       DialectQuoteIdent(u.cte_column_names[i], dialect));
				}
				return string(u.is_union_all ? "SELECT " : "SELECT DISTINCT ") + VecToSeparatedList(select_items) +
				       " FROM (" + AstToInlineSQL(*ast_node.children[0], step) + ")";
			}
			string union_kw = u.is_union_all ? " UNION ALL " : " UNION ";
			string union_sql;
			for (const auto &child : ast_node.children) {
				if (!union_sql.empty()) {
					union_sql += union_kw;
				}
				union_sql += "(" + AstToInlineSQL(*child, step) + ")";
			}
			if (u.cte_column_names.empty()) {
				return union_sql;
			}
			vector<string> aliases;
			aliases.reserve(u.cte_column_names.size());
			for (const auto &name : u.cte_column_names) {
				aliases.push_back(DialectQuoteIdent(name, dialect));
			}
			// An inline UNION has no CTE header to rename the left branch's output columns to the
			// LogicalSetOperation bindings. Add the equivalent positional boundary so a parent join/filter
			// resolves the union bindings, not stale aliases from the first branch.
			return "SELECT * FROM (" + union_sql + ") _union(" + VecToSeparatedList(aliases) + ")";
		}

		throw NotImplementedException(
		    "LPTS_UNSUPPORTED_RECURSIVE_STEP: node type '%s' cannot be serialized as inline SQL", type);
	}

	//--------------------------------------------------------------------------
	// TryFlattenMergedPipeline: fuse a maximal chain of single-child pipeline
	// operators into ONE flat SELECT, instead of emitting
	// one CTE per operator.
	//
	// Canonical operator order, OUTER → INNER:
	//   Limit → OrderBy → Project(top) → Aggregate → Project(bottom) → Filter
	// plus, at the bottom, an absorbed pushdown-free base-table scan (DuckDB).
	//
	// Realizing one flat SELECT requires FOLDING: each operator's expressions
	// reference its child's output column names, so we substitute those names
	// with their defining expressions while walking inner → outer, keeping a
	// `col_map` of output_col_name → expr (in terms of the FROM-source columns).
	//
	// Returns nullptr when `ast_node` does not begin a mergeable chain (zero
	// operators consumed) — the caller then falls through to the per-operator path.
	//--------------------------------------------------------------------------
	unique_ptr<CteNode> TryFlattenMergedPipeline(const AstNode &ast_node) {
		// Fixed slots in canonical outer→inner order. Project appears twice (above and below the
		// aggregate). A filter appears twice too: a HAVING filter sits directly above the aggregate
		// (post-aggregation), and a WHERE filter sits below it (pre-aggregation).
		enum { S_LIMIT = 0, S_ORDER, S_PROJ_TOP, S_HAVING, S_AGG, S_PROJ_BOTTOM, S_FILTER };

		const AstLimitNode *limit_n = nullptr;
		const AstOrderNode *order_n = nullptr;
		const AstProjectNode *proj_top = nullptr;
		const AstFilterNode *having_n = nullptr;
		const AstAggregateNode *agg_n = nullptr;
		const AstProjectNode *proj_bottom = nullptr;
		const AstFilterNode *filter_n = nullptr;

		// 1. Walk down, assigning each operator to the next available slot in
		//    canonical order. Stop (boundary) on out-of-order/duplicate slots,
		//    non-pipeline operators, window projections, or scalar-limits.
		int next_slot = S_LIMIT;
		int consumed = 0;
		const AstNode *cur = &ast_node;
		while (cur->children.size() == 1) {
			if (cur != &ast_node && shared_subplan_heads.count(cur)) {
				break; // a shared subplan is the FROM input of each of its consumers.
			}
			const string &t = cur->NodeType();
			int chosen = -1;
			if (t == "Limit") {
				const auto &l = static_cast<const AstLimitNode &>(*cur);
				// A child-scalar LIMIT/OFFSET needs a separate child CTE to read from — cannot fold.
				if (l.limit_needs_child_scalar || l.offset_needs_child_scalar) {
					break;
				}
				if (next_slot <= S_LIMIT) {
					chosen = S_LIMIT;
					limit_n = &l;
				}
			} else if (t == "Order") {
				if (next_slot <= S_ORDER) {
					chosen = S_ORDER;
					order_n = &static_cast<const AstOrderNode &>(*cur);
				}
			} else if (t == "Aggregate") {
				if (next_slot <= S_AGG) {
					chosen = S_AGG;
					agg_n = &static_cast<const AstAggregateNode &>(*cur);
				}
			} else if (t == "Filter") {
				// A filter directly above an aggregate is a HAVING filter (post-aggregation); only
				// admit it when there is a GROUP BY/aggregate below. Otherwise it is a WHERE filter.
				const bool is_having = cur->children[0]->NodeType() == "Aggregate" && next_slot <= S_HAVING &&
				                       !shared_subplan_heads.count(cur->children[0].get());
				if (is_having) {
					chosen = S_HAVING;
					having_n = &static_cast<const AstFilterNode &>(*cur);
				} else if (next_slot <= S_FILTER) {
					chosen = S_FILTER;
					filter_n = &static_cast<const AstFilterNode &>(*cur);
				}
			} else if (t == "Project") {
				const auto &p = static_cast<const AstProjectNode &>(*cur);
				if (p.is_window) {
					break; // window/OVER expressions must not be folded — keep separate.
				}
				if (next_slot <= S_PROJ_TOP) {
					chosen = S_PROJ_TOP;
					proj_top = &p;
				} else if (next_slot <= S_PROJ_BOTTOM) {
					chosen = S_PROJ_BOTTOM;
					proj_bottom = &p;
				}
			} else {
				break; // non-pipeline operator → boundary (the FROM input).
			}
			if (chosen < 0) {
				break; // out-of-order or duplicate slot → boundary.
			}
			next_slot = chosen + 1;
			consumed++;
			cur = cur->children[0].get();
		}

		if (consumed == 0) {
			return nullptr; // not a mergeable chain — let the per-operator path handle it.
		}

		// 2. Decide whether the bottom scan can be absorbed into the FROM clause. Absorb only a
		//    simple physical table with no pushdown (DuckDB dialect): everything else (table
		//    functions, "(SELECT 1)", ducklake, pushdown scans, other dialects) keeps
		//    GetNode::BuildBody as the single source of truth and stays its own CTE.
		//    Compute this first, with no side effects, so the early-out below is clean.
		const AstNode &input = *cur;
		const AstGetNode *absorb_get = nullptr;
		if (input.NodeType() == "Get") {
			const auto &g = static_cast<const AstGetNode &>(input);
			const bool simple_table = dialect == SqlDialect::DUCKDB && !g.catalog.empty() && g.table_filters.empty() &&
			                          g.table_name.find('(') == string::npos && g.table_name != "(SELECT 1)" &&
			                          g.table_name.find("ducklake_table_") == string::npos &&
			                          g.table_function_output_count == DConstants::INVALID_INDEX &&
			                          g.column_names.size() == g.cte_column_names.size();
			if (simple_table) {
				absorb_get = &g;
			}
		}

		// Only build a merged block when we actually fuse ≥2 components: pipeline operators plus
		// an absorbed scan. A single operator with no scan to absorb has nothing to merge, so we
		// return nullptr and let the per-operator path emit its normally-named CTE
		// (filter_/projection_/aggregate_/order_/limit_).
		const int n_ops = (limit_n ? 1 : 0) + (order_n ? 1 : 0) + (proj_top ? 1 : 0) + (having_n ? 1 : 0) +
		                  (agg_n ? 1 : 0) + (proj_bottom ? 1 : 0) + (filter_n ? 1 : 0);
		if (n_ops + (absorb_get ? 1 : 0) < 2) {
			return nullptr;
		}

		// Do not inline one projection into another when either can throw. Inlining a constant-producing
		// child can turn a runtime validation error into a binder error (for example, a dynamic JSON path
		// that becomes constant after substitution), changing the statement's planning semantics.
		if (proj_top && proj_bottom && (proj_top->can_throw || proj_bottom->can_throw)) {
			return nullptr;
		}

		// An UNGROUPED aggregate (no GROUP BY keys, e.g. an implicit single-group `count_star()` from a
		// HAVING-without-GROUP-BY) collapses its input to exactly one row purely by virtue of being an
		// aggregate. If we fuse a projection on top of it that drops every aggregate output (e.g.
		// `SELECT 1 AS one ... HAVING 1<2`), the merged SELECT would have neither an aggregate in its
		// select-list nor a GROUP BY, so it would no longer aggregate — emitting one row per input row.
		// In that case do NOT fuse: return nullptr so the aggregate stays its own CTE (which does collapse
		// to one row) and the projection reads from it. Fusion is still fine when the projection or HAVING
		// references an aggregate output (the merged SELECT then remains an aggregating query).
		if (agg_n && agg_n->group_by_columns.empty()) {
			auto token_appears = [](const string &hay, const string &needle) {
				if (needle.empty()) {
					return false;
				}
				for (size_t pos = hay.find(needle); pos != string::npos; pos = hay.find(needle, pos + 1)) {
					const bool left_ok =
					    pos == 0 || !(std::isalnum((unsigned char)hay[pos - 1]) || hay[pos - 1] == '_');
					const size_t end = pos + needle.size();
					const bool right_ok =
					    end >= hay.size() || !(std::isalnum((unsigned char)hay[end]) || hay[end] == '_');
					if (left_ok && right_ok) {
						return true;
					}
				}
				return false;
			};
			bool aggregate_output_used = false;
			// Ungrouped ⇒ every cte_column_name is an aggregate output.
			for (const string &agg_out : agg_n->cte_column_names) {
				if (proj_top) {
					for (const string &e : proj_top->expressions) {
						if (token_appears(e, agg_out)) {
							aggregate_output_used = true;
							break;
						}
					}
				}
				if (!aggregate_output_used && having_n) {
					for (const string &c : having_n->conditions) {
						if (token_appears(c, agg_out)) {
							aggregate_output_used = true;
							break;
						}
					}
				}
				if (aggregate_output_used) {
					break;
				}
			}
			if (proj_top && !aggregate_output_used) {
				return nullptr;
			}
		}

		// Materialize the FROM input: absorb the base-table scan, else recurse to a child CTE.
		unordered_map<string, string> col_map; // visible col name → folded expr over FROM source.
		vector<string> visible;                // visible column names, in order.
		SelectSource from;
		if (absorb_get) {
			from.sql = DialectQualifiedTableName(absorb_get->catalog, absorb_get->schema_path, absorb_get->table_name,
			                                     dialect);
			from.sql += RenderSnapshotSuffix(absorb_get->snapshot.get(), dialect);
			for (size_t i = 0; i < absorb_get->cte_column_names.size(); i++) {
				// Struct field-extraction columns are raw SQL expressions, emitted verbatim; plain columns
				// are quoted identifiers.
				const bool is_expr = i < absorb_get->column_is_expression.size() && absorb_get->column_is_expression[i];
				col_map[absorb_get->cte_column_names[i]] =
				    is_expr ? absorb_get->column_names[i] : DialectQuoteIdent(absorb_get->column_names[i], dialect);
				visible.push_back(absorb_get->cte_column_names[i]);
			}
		} else {
			unique_ptr<CteNode> input_cte = FlattenNode(input);
			from = {input_cte->cte_name, true};
			visible = input_cte->cte_column_list;
			for (const auto &c : input_cte->cte_column_list) {
				col_map[c] = c;
			}
			cte_nodes.push_back(std::move(input_cte));
		}

		// 3. Fold operators inner → outer, accumulating clauses and updating col_map/visible.
		auto block = make_uniq<SelectCte>(node_count, "block", vector<string>());
		auto &parts = block->parts;
		parts.from = std::move(from);

		if (filter_n) {
			for (const auto &c : filter_n->conditions) {
				parts.where_conds.push_back(SubstituteColumnTokens(c, col_map, dialect));
			}
			// Honor COLUMN_LIFETIME pruning when the filter is the outermost op; an
			// overlying projection would override `visible` anyway.
			if (!filter_n->projection_map.empty()) {
				vector<string> pruned;
				pruned.reserve(filter_n->projection_map.size());
				for (auto idx : filter_n->projection_map) {
					pruned.push_back(visible[idx.GetIndex()]);
				}
				visible = std::move(pruned);
			}
		}
		if (proj_bottom) {
			unordered_map<string, string> nm;
			vector<string> nv;
			for (size_t i = 0; i < proj_bottom->cte_column_names.size(); i++) {
				nm[proj_bottom->cte_column_names[i]] =
				    SubstituteColumnTokens(proj_bottom->expressions[i], col_map, dialect);
				nv.push_back(proj_bottom->cte_column_names[i]);
			}
			col_map = std::move(nm);
			visible = std::move(nv);
		}
		if (agg_n) {
			for (const auto &group : agg_n->group_by_columns) {
				if (IsBareUnsignedInteger(SubstituteColumnTokens(group, col_map, dialect))) {
					return nullptr;
				}
			}
			parts.group_by = SubstituteColumnTokens(agg_n->group_by_clause, col_map, dialect);
			unordered_map<string, string> nm;
			vector<string> nv;
			// Output columns are group keys first, then aggregate expressions
			// (mirrors AstToInlineSQL ordering).
			for (size_t i = 0; i < agg_n->group_by_columns.size(); i++) {
				nm[agg_n->cte_column_names[i]] = SubstituteColumnTokens(agg_n->group_by_columns[i], col_map, dialect);
				nv.push_back(agg_n->cte_column_names[i]);
			}
			for (size_t j = 0; j < agg_n->aggregate_expressions.size(); j++) {
				const string &out = agg_n->cte_column_names[agg_n->group_by_columns.size() + j];
				nm[out] = SubstituteColumnTokens(agg_n->aggregate_expressions[j], col_map, dialect);
				nv.push_back(out);
			}
			col_map = std::move(nm);
			visible = std::move(nv);
		}
		if (having_n) {
			// HAVING sits directly above the aggregate, so its conditions reference the aggregate's
			// output columns — fold them with the post-aggregate map.
			for (const auto &c : having_n->conditions) {
				parts.having_conds.push_back(SubstituteColumnTokens(c, col_map, dialect));
			}
			if (!having_n->projection_map.empty()) {
				vector<string> pruned;
				pruned.reserve(having_n->projection_map.size());
				for (auto idx : having_n->projection_map) {
					pruned.push_back(visible[idx.GetIndex()]);
				}
				visible = std::move(pruned);
			}
		}
		if (proj_top) {
			unordered_map<string, string> nm;
			vector<string> nv;
			vector<string> project_outputs;
			project_outputs.reserve(proj_top->cte_column_names.size());
			for (size_t i = 0; i < proj_top->cte_column_names.size(); i++) {
				nm[proj_top->cte_column_names[i]] = SubstituteColumnTokens(proj_top->expressions[i], col_map, dialect);
				project_outputs.push_back(proj_top->cte_column_names[i]);
				if (i < proj_top->visible_column_count) {
					nv.push_back(proj_top->cte_column_names[i]);
				}
			}
			if (order_n && !order_n->projection_map.empty()) {
				nv.clear();
				nv.reserve(order_n->projection_map.size());
				for (auto idx : order_n->projection_map) {
					if (idx.GetIndex() >= project_outputs.size()) {
						throw InternalException(
						    "LPTS ORDER: projection map index %llu out of bounds for %llu projection columns",
						    (unsigned long long)idx.GetIndex(), (unsigned long long)project_outputs.size());
					}
					nv.push_back(project_outputs[idx]);
				}
			}
			col_map = std::move(nm);
			visible = std::move(nv);
		}
		if (order_n) {
			for (const auto &it : order_n->order_items) {
				parts.order_items.push_back(SubstituteColumnTokens(it, col_map, dialect));
			}
		}
		if (limit_n) {
			parts.limit = limit_n->limit_str + (limit_n->is_percentage ? " %" : "");
			parts.offset = limit_n->offset_str;
		}

		// 4. Bind the folded expressions to their visible output names.
		LPTS_DEBUG_PRINT("[LPTS-CTE] MergedSelect: " + block->cte_name + " n_ops=" + std::to_string(n_ops) + " from='" +
		                 parts.from.sql + "'");
		node_count++;
		block->cte_column_list = std::move(visible);
		parts.select_exprs.reserve(block->cte_column_list.size());
		for (const auto &col : block->cte_column_list) {
			auto it = col_map.find(col);
			parts.select_exprs.push_back(it != col_map.end() ? it->second : col);
		}
		return block;
	}

	/// Mark a join's right (inner) side — which is always materialized in its own CTE — by appending
	/// "_materialized_for_join" to that CTE's name. Returns the new name. The right input is referenced
	/// only by this join, so renaming the node here keeps every reference consistent. DuckDB output
	/// only; other dialects keep the plain CTE name.
	string MarkRightSideMaterialized(const string &right_cte_name) {
		if (dialect != SqlDialect::DUCKDB) {
			return right_cte_name;
		}
		static const string kSuffix = "_materialized_for_join";
		for (auto &node : cte_nodes) {
			if (node->cte_name == right_cte_name) {
				node->cte_name = right_cte_name + kSuffix;
				return node->cte_name;
			}
		}
		return right_cte_name; // not found (e.g. shared/registered CTE) — leave unchanged.
	}

	/// Mirrors DuckDB's CTEInlining::EndsInAggregateOrDistinct, which keeps such a CTE materialized
	/// when it is read more than once.
	static bool EndsInAggregate(const AstNode &ast_node) {
		const string &type = ast_node.NodeType();
		if (type == "Aggregate" || type == "Distinct" ||
		    (type == "Project" && static_cast<const AstProjectNode &>(ast_node).is_window)) {
			return true;
		}
		return ast_node.children.size() == 1 && EndsInAggregate(*ast_node.children[0]);
	}

	//--------------------------------------------------------------------------
	// FlattenNode: post-order walk → produce CteNode for each AstNode
	//--------------------------------------------------------------------------
	unique_ptr<CteNode> FlattenNode(const AstNode &ast_node) {
		auto cte = FlattenOperator(ast_node);
		// A wrapper node (e.g. MaterializedCte) returns the CTE of the operator it wraps: keep that operator's facts.
		cte->ends_in_aggregate = cte->ends_in_aggregate || EndsInAggregate(ast_node);
		if (cte_operators) {
			cte_operators->emplace(cte.get(), &ast_node);
		}
		return cte;
	}

	unique_ptr<CteNode> FlattenOperator(const AstNode &ast_node) {
		const string &type = ast_node.NodeType();

		// MaterializedCte: must flatten body first, store body info, then flatten outer query.
		// This ordering ensures CteRef nodes in the outer query can resolve the body CTE name.
		if (type == "MaterializedCte") {
			const AstMaterializedCteNode &mat = static_cast<const AstMaterializedCteNode &>(ast_node);
			LPTS_DEBUG_PRINT("[LPTS-CTE] MaterializedCte: flattening body (cte_table_index=" +
			                 std::to_string(mat.cte_table_index.index) + ")");
			unique_ptr<CteNode> body_last = FlattenNode(*ast_node.children[0]);
			body_last->materialized = mat.force_materialization;
			cte_index_to_body_info[mat.cte_table_index] = {body_last->cte_name, body_last->cte_column_list};
			cte_nodes.push_back(std::move(body_last));
			LPTS_DEBUG_PRINT("[LPTS-CTE] MaterializedCte: body stored as '" +
			                 cte_index_to_body_info[mat.cte_table_index].first + "', flattening outer query");
			return FlattenNode(*ast_node.children[1]);
		}

		// CteRef: leaf node — create a GetNode that reads from the materialized body CTE.
		// The body's LPTS column names become the SELECT list; this CTE's column names become the header.
		if (type == "CteRef") {
			const AstCteRefNode &cte_ref_node = static_cast<const AstCteRefNode &>(ast_node);
			auto it = cte_index_to_body_info.find(cte_ref_node.cte_table_index);
			if (it == cte_index_to_body_info.end()) {
				throw InternalException("LPTS: CteRef references unknown materialized CTE index %llu",
				                        (unsigned long long)cte_ref_node.cte_table_index.index);
			}
			const string &body_lpts_name = it->second.first;
			const vector<string> &body_lpts_cols = it->second.second;
			const size_t my_index = node_count++;
			LPTS_DEBUG_PRINT("[LPTS-CTE] CteRef: scan_" + std::to_string(my_index) + " -> SELECT FROM '" +
			                 body_lpts_name + "'");
			// scan_N(ref_col1, ...) AS (SELECT body_col1, ... FROM body_lpts_name)
			auto scan = make_uniq<GetNode>(my_index, cte_ref_node.cte_column_names, body_lpts_name, body_lpts_cols);
			if (DialectUsesBacktickQuotedIdentifiers(dialect)) {
				// These are generated bindings and still need to follow the producer's renames.
				scan->column_is_expression.assign(body_lpts_cols.size(), true);
			}
			return scan;
		}

		// DelimJoin: special ordering — flatten outer (left) child first, then register the
		// DELIM_GET source CTE name, then flatten inner (right) child, then create JOIN CTE.
		// This mirrors the MaterializedCte pattern of controlling child ordering.
		if (type == "DelimJoin") {
			const AstDelimJoinNode &dj = static_cast<const AstDelimJoinNode &>(ast_node);
			D_ASSERT(ast_node.children.size() == 2);

			// 1. Flatten outer (left) child.
			unique_ptr<CteNode> left_cte = FlattenNode(*ast_node.children[0]);
			string left_cte_name = left_cte->cte_name;
			vector<string> left_cte_cols = left_cte->cte_column_list;
			LPTS_DEBUG_PRINT("[LPTS-CTE] DelimJoin: left_cte='" + left_cte_name +
			                 "' n_delim_tis=" + std::to_string(dj.delim_table_indices.size()));
			cte_nodes.push_back(std::move(left_cte));

			// 2. Register the outer CTE as the source for ALL DELIM_GETs in the inner subtree.
			for (const TableIndex dti : dj.delim_table_indices) {
				LPTS_DEBUG_PRINT("[LPTS-CTE] DelimJoin: registering delim_ti=" + std::to_string(dti.index) + " -> '" +
				                 left_cte_name + "'");
				delim_get_source_cte[dti] = left_cte_name;
			}

			// 3. Flatten inner (right) child. AstDelimGetNode will pick up delim_get_source_cte.
			unique_ptr<CteNode> right_cte = FlattenNode(*ast_node.children[1]);
			string right_cte_name = right_cte->cte_name;
			vector<string> right_cte_cols = right_cte->cte_column_list;
			cte_nodes.push_back(std::move(right_cte));

			// 4. Create the DELIM_JOIN as a regular JOIN CTE.
			const size_t my_index = node_count++;
			const string right_name = MarkRightSideMaterialized(right_cte_name);
			vector<string> conditions =
			    QualifyAmbiguousJoinConditions(dj.conditions, left_cte_cols, right_cte_cols, left_cte_name, right_name);
			LPTS_DEBUG_PRINT("[LPTS-CTE] DelimJoin: join_" + std::to_string(my_index) + " LEFT='" + left_cte_name +
			                 "' RIGHT='" + right_name + "' mark_expr='" + dj.mark_expression + "'");
			auto join_node = make_uniq<JoinNode>(my_index, dj.cte_column_names, left_cte_name, right_name, dj.join_type,
			                                     conditions, dj.mark_expression);
			join_node->is_delim_join = true;
			join_node->mark_lhs_key = dj.mark_lhs_key;
			join_node->mark_rhs_key = dj.mark_rhs_key;
			join_node->mark_correlation_conditions = dj.mark_correlation_conditions;
			join_node->mark_membership_conditions = dj.mark_membership_conditions;
			join_node->mark_membership_comparisons = dj.mark_membership_comparisons;
			join_node->mark_membership_lhs = dj.mark_membership_lhs;
			join_node->mark_membership_rhs = dj.mark_membership_rhs;
			join_node->mark_join_has_equality = dj.mark_join_has_equality;
			return join_node;
		}

		// DelimGet: leaf node — creates a SELECT DISTINCT CTE from the outer left CTE.
		// The outer left CTE name was registered by the parent DelimJoin handler above.
		if (type == "DelimGet") {
			const AstDelimGetNode &dg = static_cast<const AstDelimGetNode &>(ast_node);
			auto it = delim_get_source_cte.find(dg.table_index);
			if (it == delim_get_source_cte.end()) {
				throw NotImplementedException("LPTS_UNSUPPORTED_DELIM_GET: nested table_index=%llu is not implemented "
				                              "without a parent DelimJoin source",
				                              (unsigned long long)dg.table_index.index);
			}
			const string &source_cte_name = it->second;
			const size_t my_index = node_count++;
			LPTS_DEBUG_PRINT("[LPTS-CTE] DelimGet: scan_" + std::to_string(my_index) + " SELECT DISTINCT FROM '" +
			                 source_cte_name + "'");
			return make_uniq<DelimGetNode>(my_index, dg.cte_column_names, source_cte_name, dg.source_col_names);
		}

		// RecursiveCte: flatten anchor first (as flat CTEs), then generate inline SQL for the
		// recursive step (to avoid forward references to the recursive CTE name), then create
		// the RecursiveCteNode. Returns a GetNode that maps the recursive CTE's exposed columns
		// to the LPTS-prefixed names expected by parent operators.
		if (type == "RecursiveCte") {
			const AstRecursiveCteNode &rec = static_cast<const AstRecursiveCteNode &>(ast_node);
			D_ASSERT(ast_node.children.size() == 2);

			// 1. Flatten anchor: push all anchor flat CTEs; anchor_tail is the last one.
			unique_ptr<CteNode> anchor_tail = FlattenNode(*ast_node.children[0]);
			const string anchor_cte_name = anchor_tail->cte_name;
			const vector<string> anchor_lpts_cols = anchor_tail->cte_column_list;
			cte_nodes.push_back(std::move(anchor_tail));

			// 2. Derive the stripped column names (user-visible, e.g. "n") for the CTE header. Dedup
			//    (case-insensitively, like DuckDB's resolution): two anchor outputs can strip to the same
			//    bare name (e.g. an anchor projecting one source column twice), and a CTE header must not
			//    declare duplicate columns.
			vector<string> stripped_cols;
			unordered_set<string> seen_stripped;
			for (const string &c : anchor_lpts_cols) {
				const size_t pos = c.find('_');
				string bare = (pos != string::npos && pos + 1 < c.size()) ? c.substr(pos + 1) : c;
				string candidate = bare;
				for (idx_t suffix = 1; seen_stripped.count(StringUtil::Lower(candidate)) > 0; suffix++) {
					candidate = bare + "_" + std::to_string(suffix);
				}
				seen_stripped.insert(StringUtil::Lower(candidate));
				stripped_cols.push_back(std::move(candidate));
			}

			// 3. Assign the recursive CTE's index and name; register in cte_index_to_body_info
			//    so self-referencing CteRef nodes inside the recursive step can resolve to it.
			const size_t rec_index = node_count++;
			const string rec_name = "t" + std::to_string(rec_index) + "_recursive_cte";
			cte_index_to_body_info[rec.cte_table_index] = {rec_name, stripped_cols};
			LPTS_DEBUG_PRINT("[LPTS-CTE] RecursiveCte: " + rec_name + " anchor='" + anchor_cte_name +
			                 "' stripped_cols=[" + VecToSeparatedList(stripped_cols) + "]");

			// 4. Generate inline SQL for the recursive step.
			InlineStep step;
			string recursive_step_sql = AstToInlineSQL(*ast_node.children[1], step);
			LPTS_DEBUG_PRINT("[LPTS-CTE] RecursiveCte: recursive_step_sql='" + recursive_step_sql + "'");

			// 5. Push the RecursiveCteNode and mark the list as recursive.
			cte_nodes.push_back(make_uniq<RecursiveCteNode>(rec_index, stripped_cols, anchor_cte_name, anchor_lpts_cols,
			                                                std::move(recursive_step_sql), std::move(step.cte_reads),
			                                                rec.union_all));
			has_recursive_cte = true;

			// 6. Return a GetNode that maps the recursive CTE's exposed column names (stripped)
			//    to the LPTS-prefixed names (output_col_names) that parent nodes expect.
			const size_t scan_index = node_count++;
			LPTS_DEBUG_PRINT("[LPTS-CTE] RecursiveCte: scan_" + std::to_string(scan_index) + " -> SELECT FROM '" +
			                 rec_name + "'");
			return make_uniq<GetNode>(scan_index, rec.output_col_names, rec_name, std::move(stripped_cols));
		}

		// Pipeline fusion: try to collapse a chain of single-child pipeline operators
		// into one flat SELECT. Runs after the special-ordering cases above (which must
		// keep their bespoke flattening) and before the generic per-operator path.
		if (merge_pipeline) {
			if (auto merged = TryFlattenMergedPipeline(ast_node)) {
				return merged;
			}
		}

		// 1. Recurse into children first (post-order), remembering each child's CTE
		//    name so the parent can reference it by name. We keep the name (not the
		//    child's idx) because UNION flattening may insert intermediate CTEs into
		//    cte_nodes; once that happens, a child's idx no longer equals its vector
		//    position, and `cte_nodes[idx]` silently picks up the wrong CTE.
		vector<string> children_names;
		vector<vector<string>> children_column_lists;
		for (const auto &child : ast_node.children) {
			unique_ptr<CteNode> child_cte = FlattenNode(*child);
			children_names.push_back(child_cte->cte_name);
			children_column_lists.push_back(child_cte->cte_column_list);
			cte_nodes.push_back(std::move(child_cte));
		}

		// 2. Assign an index to this node.
		const size_t my_index = node_count++;

		// 3. Create the CteNode matching this AstNode type.
		if (type == "Get") {
			const AstGetNode &get = static_cast<const AstGetNode &>(ast_node);
			// Dialect-specific table reference:
			//   DuckDB:   catalog.schema.table  (e.g. memory.main.users)
			//   Postgres: table                 (e.g. users)
			string catalog_out = DialectUsesUnqualifiedTableNames(dialect) ? "" : get.catalog;
			vector<string> schema_path_out =
			    DialectUsesUnqualifiedTableNames(dialect) ? vector<string>() : get.schema_path;
			string input_cte_name = children_names.empty() ? string() : children_names[0];
			auto get_node = make_uniq<GetNode>(my_index, get.cte_column_names, catalog_out, schema_path_out,
			                                   get.table_name, get.table_filters, get.column_names, input_cte_name,
			                                   get.table_function_output_count);
			get_node->table_function_alias = get.table_function_alias;
			get_node->snapshot = get.snapshot ? get.snapshot->Copy() : nullptr;
			get_node->column_is_expression = get.column_is_expression;
			get_node->spark_broadcast_hint =
			    emit_spark_hints && dialect == SqlDialect::SPARK && IsOpenIvmDeltaTable(get.table_name);
			return unique_ptr<CteNode>(std::move(get_node));
		}

		if (type == "Filter") {
			const AstFilterNode &filter = static_cast<const AstFilterNode &>(ast_node);
			vector<string> filter_columns = children_column_lists[0];
			if (!filter.projection_map.empty()) {
				filter_columns.clear();
				filter_columns.reserve(filter.projection_map.size());
				for (auto idx : filter.projection_map) {
					filter_columns.push_back(children_column_lists[0][idx.GetIndex()]);
				}
			}
			auto node = make_uniq<SelectCte>(my_index, "filter", std::move(filter_columns), children_names[0]);
			node->parts.where_conds = filter.conditions;
			node->spark_broadcast_hint = cte_nodes.back()->spark_broadcast_hint;
			return node;
		}

		if (type == "Project") {
			const AstProjectNode &proj = static_cast<const AstProjectNode &>(ast_node);
			auto node = make_uniq<ProjectNode>(my_index, proj.cte_column_names, children_names[0], proj.expressions);
			node->spark_broadcast_hint = cte_nodes.back()->spark_broadcast_hint;
			return node;
		}

		if (type == "Aggregate") {
			const AstAggregateNode &agg = static_cast<const AstAggregateNode &>(ast_node);
			auto node = make_uniq<SelectCte>(my_index, "aggregate", agg.cte_column_names);
			node->parts.from = {children_names[0], true};
			auto &items = node->parts.select_exprs;
			items.reserve(agg.group_by_columns.size() + agg.aggregate_expressions.size());
			items.insert(items.end(), agg.group_by_columns.begin(), agg.group_by_columns.end());
			items.insert(items.end(), agg.aggregate_expressions.begin(), agg.aggregate_expressions.end());
			node->parts.group_by = agg.group_by_clause;
			node->spark_broadcast_hint = cte_nodes.back()->spark_broadcast_hint;
			return node;
		}

		if (type == "Join") {
			const AstJoinNode &join = static_cast<const AstJoinNode &>(ast_node);
			const string right_name = MarkRightSideMaterialized(children_names[1]);
			vector<string> conditions = QualifyAmbiguousJoinConditions(
			    join.conditions, children_column_lists[0], children_column_lists[1], children_names[0], right_name);
			vector<string> select_expressions = join.select_expressions;
			if (select_expressions.empty()) {
				select_expressions = BuildQualifiedDefaultJoinSelectExpressions(join.join_type, children_column_lists,
				                                                                {children_names[0], right_name},
				                                                                join.cte_column_names.size());
			} else {
				select_expressions =
				    QualifySimpleJoinSelectExpressions(select_expressions, children_column_lists[0],
				                                       children_column_lists[1], children_names[0], right_name);
			}
			auto join_node = make_uniq<JoinNode>(
			    my_index, join.cte_column_names, children_names[0], right_name, join.join_type, conditions,
			    join.mark_expression, join.is_asof, cte_nodes[cte_nodes.size() - 2]->spark_broadcast_hint,
			    cte_nodes[cte_nodes.size() - 1]->spark_broadcast_hint, select_expressions);
			join_node->mark_lhs_key = join.mark_lhs_key;
			join_node->mark_rhs_key = join.mark_rhs_key;
			join_node->mark_correlation_conditions = join.mark_correlation_conditions;
			join_node->mark_membership_conditions = join.mark_membership_conditions;
			join_node->mark_membership_comparisons = join.mark_membership_comparisons;
			join_node->mark_membership_lhs = join.mark_membership_lhs;
			join_node->mark_membership_rhs = join.mark_membership_rhs;
			join_node->mark_join_has_equality = join.mark_join_has_equality;
			join_node->native_mark_syntax_supported = join.native_mark_syntax_supported;
			return join_node;
		}

		if (type == "PositionalJoin") {
			const AstPositionalJoinNode &join = static_cast<const AstPositionalJoinNode &>(ast_node);
			const string right_name = MarkRightSideMaterialized(children_names[1]);
			return make_uniq<PositionalJoinNode>(my_index, join.cte_column_names, children_names[0], right_name);
		}

		if (type == "Sample") {
			const AstSampleNode &sample = static_cast<const AstSampleNode &>(ast_node);
			const auto &cols = sample.cte_column_names.empty() ? children_column_lists[0] : sample.cte_column_names;
			auto node = make_uniq<SelectCte>(my_index, "sample", cols);
			node->parts.select_exprs = cols;
			node->parts.from.sql = children_names[0] + " USING SAMPLE " + sample.sample_clause;
			node->parts.additional_cte_reads.push_back(children_names[0]);
			return node;
		}

		if (type == "Union") {
			const AstUnionNode &u = static_cast<const AstUnionNode &>(ast_node);
			if (children_names.empty()) {
				throw InternalException("LPTS UNION: missing input");
			}
			if (children_names.size() == 1) {
				return make_uniq<ProjectNode>(my_index, u.cte_column_names, children_names[0],
				                              children_column_lists[0]);
			}
			auto take_branch = [&](size_t i) {
				return UnionNode::Branch {std::move(children_names[i]), std::move(children_column_lists[i])};
			};
			if (u.is_union_all) {
				// Keep the bound arms in one UNION ALL without absorbing any nested set operations.
				LPTS_DEBUG_PRINT("[LPTS-CTE] Union: rendering " + std::to_string(children_names.size()) +
				                 " UNION ALL arms in one CTE");
				vector<UnionNode::Branch> branches;
				branches.reserve(children_names.size());
				for (size_t i = 0; i < children_names.size(); i++) {
					branches.push_back(take_branch(i));
				}
				return make_uniq<UnionNode>(my_index, u.cte_column_names, std::move(branches), true);
			}
			// Keep the existing DISTINCT UNION boundaries.
			auto previous = take_branch(0);
			for (size_t i = 1; i + 1 < children_names.size(); i++) {
				vector<UnionNode::Branch> branches {std::move(previous), take_branch(i)};
				auto intermediate = make_uniq<UnionNode>(node_count++, u.cte_column_names, std::move(branches), false);
				previous = {intermediate->cte_name, u.cte_column_names};
				cte_nodes.push_back(std::move(intermediate));
			}
			vector<UnionNode::Branch> branches {std::move(previous), take_branch(children_names.size() - 1)};
			return make_uniq<UnionNode>(my_index, u.cte_column_names, std::move(branches), false);
		}

		if (type == "SetOperation") {
			const AstSetOperationNode &s = static_cast<const AstSetOperationNode &>(ast_node);
			if (children_names.size() != 2) {
				throw InternalException("AstFlattener: EXCEPT/INTERSECT expected exactly two children");
			}
			if (children_column_lists[0].size() < s.cte_column_names.size() ||
			    children_column_lists[1].size() < s.cte_column_names.size()) {
				throw InternalException("AstFlattener: EXCEPT/INTERSECT child has fewer columns than output");
			}
			vector<string> left_select_columns(children_column_lists[0].begin(),
			                                   children_column_lists[0].begin() + s.cte_column_names.size());
			vector<string> right_select_columns(children_column_lists[1].begin(),
			                                    children_column_lists[1].begin() + s.cte_column_names.size());
			return make_uniq<CteSetOperationNode>(my_index, s.cte_column_names, children_names[0], children_names[1],
			                                      s.op_name, std::move(left_select_columns),
			                                      std::move(right_select_columns), s.output_collations, s.is_all);
		}

		if (type == "Order") {
			const AstOrderNode &o = static_cast<const AstOrderNode &>(ast_node);
			const auto &cols = o.cte_column_names.empty() ? children_column_lists[0] : o.cte_column_names;
			auto node = make_uniq<SelectCte>(my_index, "order", cols, children_names[0]);
			node->parts.order_items = o.order_items;
			return node;
		}

		if (type == "Limit") {
			const AstLimitNode &l = static_cast<const AstLimitNode &>(ast_node);
			const auto &cols = l.cte_column_names.empty() ? children_column_lists[0] : l.cte_column_names;
			auto node = make_uniq<SelectCte>(my_index, "limit", cols, children_names[0]);
			auto &parts = node->parts;
			auto render_bound = [&](const string &value, bool needs_child_scalar) {
				if (value.empty() || !needs_child_scalar) {
					return value;
				}
				parts.additional_cte_reads.push_back(children_names[0]);
				return "(SELECT first(" + value + ") FROM " + children_names[0] + ")";
			};
			parts.limit = render_bound(l.limit_str, l.limit_needs_child_scalar);
			if (l.is_percentage && !parts.limit.empty()) {
				parts.limit += " %";
			}
			parts.offset = render_bound(l.offset_str, l.offset_needs_child_scalar);
			return node;
		}
		if (type == "TopN") {
			const auto &top = static_cast<const AstTopNNode &>(ast_node);
			auto node = make_uniq<SelectCte>(my_index, "topn", top.cte_column_names, children_names[0]);
			node->parts.order_items = top.order_items;
			if (top.limit > 0) {
				node->parts.limit = std::to_string(top.limit);
			}
			if (top.offset > 0) {
				node->parts.offset = std::to_string(top.offset);
			}
			return node;
		}
		if (type == "Distinct") {
			const AstDistinctNode &d = static_cast<const AstDistinctNode &>(ast_node);
			const auto &cols = d.cte_column_names.empty() ? children_column_lists[0] : d.cte_column_names;
			auto distinct_node = make_uniq<DistinctNode>(my_index, cols, children_names[0]);
			distinct_node->is_distinct_on = d.is_distinct_on;
			distinct_node->distinct_on_targets = d.distinct_on_targets;
			distinct_node->distinct_on_orders = d.distinct_on_orders;
			return distinct_node;
		}

		// Operators not yet implemented.
		throw NotImplementedException(
		    "LPTS_UNSUPPORTED_OPERATOR: AST node type '%s' is not yet implemented by the flattener", type);
	}

public:
	explicit AstFlattener(SqlDialect dialect = SqlDialect::DUCKDB, bool emit_spark_hints = false,
	                      bool merge_pipeline = true)
	    : dialect(dialect), emit_spark_hints(emit_spark_hints), merge_pipeline(merge_pipeline) {
	}

	/// Find the operators that head a repeated subplan. Fusion hides a repeat when the copies fuse with
	/// different consumers (one into a HAVING block, the other below a second aggregate), so compare the
	/// copies in the one-CTE-per-operator layout, where every operator has its own CTE.
	void FindSharedSubplanHeads(const AstNode &plan, bool aggregates_only) {
		AstFlattener operators(dialect, emit_spark_hints, /*merge_pipeline=*/false);
		unordered_map<const CteNode *, const AstNode *> operator_of;
		operators.cte_operators = &operator_of;
		try {
			operators.cte_nodes.push_back(operators.FlattenNode(plan));
		} catch (std::exception &) {
			// The fused layout can serialize plans that the per-operator layout refuses. Those keep their copies.
			return;
		}
		if (operators.has_recursive_cte) {
			return;
		}
		for (auto head : FindSharedCteHeads(operators.cte_nodes, dialect, aggregates_only)) {
			auto op = operator_of.find(head);
			if (op != operator_of.end()) {
				shared_subplan_heads.insert(op->second);
			}
		}
		LPTS_DEBUG_PRINT("[LPTS-CTE] " + std::to_string(shared_subplan_heads.size()) + " shared subplan heads");
	}

	/// Flatten the AST rooted at `root` into a CteList.
	/// The root node is handled specially (it produces the FinalReadNode).
	unique_ptr<CteList> Flatten(const AstNode &root) {
		const string &type = root.NodeType();
		const AstNode &plan = type == "Insert" ? *root.children[0] : root;
		if (merge_pipeline && dialect == SqlDialect::DUCKDB &&
		    (root.plan_is_repeatable || root.share_repeated_aggregates)) {
			FindSharedSubplanHeads(plan, !root.plan_is_repeatable);
		}

		// INSERT INTO: the root is an AstInsertNode wrapping a child plan.
		if (type == "Insert") {
			const AstInsertNode &ins = static_cast<const AstInsertNode &>(root);
			D_ASSERT(root.children.size() == 1);
			cte_nodes.push_back(FlattenNode(plan));
			return make_uniq<CteList>(std::move(cte_nodes), InsertNode {ins.target_table, ins.action_type},
			                          has_recursive_cte, dialect, root.plan_is_repeatable,
			                          root.share_repeated_aggregates);
		}

		// Regular SELECT: FlattenNode handles the entire subtree bottom-up.
		unique_ptr<CteNode> last_cte = FlattenNode(root);

		// Build the FinalReadNode: maps CTE column names back to original names.
		FinalReadNode final_node;
		const vector<string> &cte_cols = (type == "Project")
		                                     ? static_cast<const AstProjectNode &>(root).cte_column_names
		                                     : last_cte->cte_column_list;
		const idx_t visible_count =
		    root.visible_output_count == DConstants::INVALID_INDEX ? cte_cols.size() : root.visible_output_count;
		if (visible_count > cte_cols.size() || visible_count > last_cte->cte_column_list.size()) {
			throw InternalException("LPTS: final query has fewer columns than its logical output");
		}

		final_node.final_column_list.reserve(visible_count);
		for (idx_t i = 0; i < visible_count; i++) {
			final_node.final_column_list.push_back(StripGeneratedTablePrefix(cte_cols[i]));
		}
		cte_nodes.push_back(std::move(last_cte));
		return make_uniq<CteList>(std::move(cte_nodes), std::move(final_node), has_recursive_cte, dialect,
		                          root.plan_is_repeatable, root.share_repeated_aggregates);
	}
};

//==============================================================================
// Phase 2 entry point
//==============================================================================
unique_ptr<CteList> AstToCteList(const AstNode &root, SqlDialect dialect, bool emit_spark_hints, bool merge_pipeline) {
	// openivm-spark's refresh rewriter drives its statement-by-statement rewriting off the
	// classic per-operator CTE layout (scan_0 / aggregate_1 / …). Pipeline fusion collapses
	// those into one flat SELECT, which that rewriter mis-handles — the Spark MV ends up with
	// wrong contents even though the fused SQL is correct in native DuckDB. Fusion is a pure
	// optimization, so keep it off for the SPARK dialect.
	if (dialect == SqlDialect::SPARK) {
		merge_pipeline = false;
	}
	AstFlattener flattener(dialect, emit_spark_hints, merge_pipeline);
	return flattener.Flatten(root);
}

} // namespace duckdb
