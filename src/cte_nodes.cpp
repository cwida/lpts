//==============================================================================
// cte_nodes.cpp
//
// CTE node class implementations: ToQuery() for each node type, and CteList
// serialization to a SQL string.
//==============================================================================

#include "cte_nodes.hpp"
#include "lpts_helpers.hpp"
#include "lpts_debug.hpp"
#include "lpts_sql_scanner.hpp"
#include "duckdb/parser/expression/subquery_expression.hpp"
#include "duckdb/parser/parsed_expression_iterator.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/query_node/recursive_cte_node.hpp"
#include "duckdb/parser/query_node/select_node.hpp"
#include "duckdb/parser/query_node/set_operation_node.hpp"
#include "duckdb/parser/statement/insert_statement.hpp"
#include "duckdb/parser/tableref/list.hpp"
#include "duckdb/parser/keyword_helper.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/planner/operator/logical_set_operation.hpp"
#include "duckdb/planner/expression/bound_lambda_expression.hpp"
#include "duckdb/planner/expression/bound_lambdaref_expression.hpp"
#include "duckdb/planner/expression/bound_operator_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/function/lambda_functions.hpp"

#include <variant>

namespace duckdb {

namespace {

bool GetNodeColumnsAreExpressions(const string &table_name) {
	return table_name == "(SELECT 1)";
}

// Render a scan's projected columns: plain identifiers are dialect-quoted; entries flagged in `is_expr`
// (struct field-extraction pushdowns like `struct_extract(c, 'a')`) are emitted verbatim. `is_expr` may be
// empty (or shorter than `column_names`), in which case the missing entries are treated as identifiers.
vector<string> RenderGetSelectColumns(const vector<string> &column_names, const vector<bool> &is_expr,
                                      SqlDialect dialect) {
	vector<string> out;
	out.reserve(column_names.size());
	for (size_t i = 0; i < column_names.size(); i++) {
		const bool raw = i < is_expr.size() && is_expr[i];
		out.push_back(raw ? column_names[i] : DialectQuoteIdent(column_names[i], dialect));
	}
	return out;
}

void RequireDuckDBDialect(SqlDialect dialect, const string &node_name, const string &feature) {
	if (dialect == SqlDialect::DUCKDB) {
		return;
	}
	throw NotImplementedException("LPTS_UNSUPPORTED_DIALECT_FEATURE: %s: %s is only implemented for the DuckDB dialect",
	                              node_name, feature);
}

//------------------------------------------------------------------------------
// Pretty-printer helpers.
//
// A SELECT block is laid out with each clause keyword left-aligned at column `pos` and the
// expression area starting at `pos + 8` (or `pos + 10` when GROUP BY / ORDER BY is present, so the
// 8-char keywords still fit). Comma/AND-separated lists wrap when they would exceed `MAX_WIDTH`,
// continuing aligned at the expression-area column. A single expression is never broken internally.
//------------------------------------------------------------------------------
constexpr size_t MAX_WIDTH = 100;
constexpr size_t INDENT_WIDTH = 4;

static bool HasOnlyOrderModifiers(const string &item, size_t position) {
	while (position < item.size() && item[position] == ' ') {
		position++;
	}
	auto consume = [&](const string &modifier) {
		if (item.compare(position, modifier.size(), modifier) != 0) {
			return false;
		}
		position += modifier.size();
		while (position < item.size() && item[position] == ' ') {
			position++;
		}
		return true;
	};
	consume("ASC") || consume("DESC");
	consume("NULLS FIRST") || consume("NULLS LAST");
	return position == item.size();
}

/// A substituted constant projection in ORDER BY would be re-read as an ordinal (integer) or rejected
/// as an ineffective non-integer literal. Ordering by a constant is a semantic no-op, so drop it.
bool IsConstantOrderItem(const string &item, SqlDialect dialect) {
	size_t p = 0;
	if (p < item.size() && item[p] == '-') {
		p++;
	}
	const size_t digits_start = p;
	while (p < item.size() && isdigit(static_cast<unsigned char>(item[p]))) {
		p++;
	}
	if (p != digits_start && HasOnlyOrderModifiers(item, p)) {
		return true;
	}
	if (!item.empty() && item[0] == '\'') {
		p = DialectSkipQuotedToken(item, 0, dialect);
		const bool terminated = p > 1 && (p < item.size() || item.back() == '\'');
		return terminated && HasOnlyOrderModifiers(item, p);
	}
	for (const string &literal : {"true", "false", "NULL"}) {
		if (item.size() >= literal.size() && StringUtil::CIEquals(item.substr(0, literal.size()), literal) &&
		    HasOnlyOrderModifiers(item, literal.size())) {
			return true;
		}
	}
	return false;
}

vector<string> GuardOrdinalOrderItems(const vector<string> &items, SqlDialect dialect) {
	vector<string> out;
	out.reserve(items.size());
	for (const auto &it : items) {
		if (!IsConstantOrderItem(it, dialect)) {
			out.push_back(it);
		}
	}
	return out;
}

template <class SELECT, class VISITOR>
void VisitSelectSources(SELECT &parts, VISITOR visit) {
	visit(parts.from);
	if (parts.join) {
		visit(parts.join->right);
	}
}

void AppendJoin(std::ostringstream &s, const SelectJoin &join, const string &separator) {
	s << separator << EnumUtil::ToString(join.type) << " JOIN " << join.right.sql << separator << "ON "
	  << join.condition;
}

/// Single-line tail (" FROM ... [WHERE ...] [GROUP BY ...] [HAVING ...] [ORDER BY ...] [LIMIT/OFFSET]").
string RenderTail(const SelectParts &p, SqlDialect dialect) {
	std::ostringstream t;
	t << " FROM " << p.from.sql;
	if (p.join) {
		AppendJoin(t, *p.join, " ");
	}
	if (!p.where_conds.empty()) {
		t << " WHERE ";
		for (size_t i = 0; i < p.where_conds.size(); i++) {
			t << (i ? " AND " : "") << "(" << p.where_conds[i] << ")";
		}
	}
	if (!p.group_by.empty()) {
		t << " GROUP BY " << p.group_by;
	}
	if (!p.having_conds.empty()) {
		t << " HAVING ";
		for (size_t i = 0; i < p.having_conds.size(); i++) {
			t << (i ? " AND " : "") << "(" << p.having_conds[i] << ")";
		}
	}
	const vector<string> tail_order_items = GuardOrdinalOrderItems(p.order_items, dialect);
	if (!tail_order_items.empty()) {
		t << " ORDER BY " << VecToSeparatedList(tail_order_items);
	}
	if (!p.limit.empty()) {
		t << " LIMIT " << p.limit;
	}
	if (!p.offset.empty()) {
		t << " OFFSET " << p.offset;
	}
	return t.str();
}

/// Append `items` joined by `sep`, breaking to a new line indented to `indent` columns whenever the
/// running line would exceed MAX_WIDTH (but always after at least one item). `col` tracks/returns the
/// current column.
void AppendWrapped(std::ostringstream &s, size_t &col, const vector<string> &items, const string &sep, size_t indent) {
	for (size_t i = 0; i < items.size(); i++) {
		if (i == 0) {
			s << items[i];
			col += items[i].size();
			continue;
		}
		// Reserve one char for the trailing separator that lands on this line if the next item wraps,
		// so a "..., item," line still fits within MAX_WIDTH.
		const size_t reserve = (i + 1 < items.size()) ? 1 : 0;
		if (col + sep.size() + items[i].size() + reserve <= MAX_WIDTH) {
			s << sep << items[i];
			col += sep.size() + items[i].size();
		} else {
			string trimmed = sep;
			while (!trimmed.empty() && trimmed.back() == ' ') {
				trimmed.pop_back();
			}
			s << trimmed << "\n" << string(indent, ' ') << items[i];
			col = indent + items[i].size();
		}
	}
}

/// Emit one clause line: "<pos spaces><keyword><pad><prefix><wrapped items>".
void EmitClauseList(std::ostringstream &s, size_t pos, size_t expr_col, const string &keyword, const string &prefix,
                    const vector<string> &items, const string &sep) {
	s << string(pos, ' ') << keyword;
	const size_t kwend = pos + keyword.size();
	size_t col = expr_col;
	if (kwend < expr_col) {
		s << string(expr_col - kwend, ' ');
	} else {
		s << ' ';
		col = kwend + 1;
	}
	if (!prefix.empty()) {
		s << prefix;
		col += prefix.size();
	}
	AppendWrapped(s, col, items, sep, expr_col);
}

/// Emit one clause line carrying a single (non-wrapped) value.
void EmitClauseValue(std::ostringstream &s, size_t pos, size_t expr_col, const string &keyword, const string &value) {
	s << string(pos, ' ') << keyword;
	const size_t kwend = pos + keyword.size();
	s << (kwend < expr_col ? string(expr_col - kwend, ' ') : string(" "));
	s << value;
}

/// Pretty-print a SELECT block at indent `pos`. When `out_names` is empty the select expressions are
/// printed as-is (the enclosing CTE header names the columns); otherwise each is aliased to its output
/// name (a redundant "x AS x" is dropped).
string RenderSelectPretty(const SelectParts &p, const vector<string> &out_names, size_t pos, SqlDialect dialect,
                          bool multiline_join = false) {
	const size_t expr_col = pos + ((!p.group_by.empty() || !p.order_items.empty()) ? 10 : 8);
	vector<string> select_items;
	select_items.reserve(p.select_exprs.size());
	if (p.select_exprs.empty()) {
		// Preserve the cardinality of an internal relation with no named outputs.
		select_items.emplace_back("1");
	}
	for (size_t i = 0; i < p.select_exprs.size(); i++) {
		if (out_names.empty()) {
			select_items.push_back(p.select_exprs[i]);
		} else {
			const string nm = DialectQuoteIdent(out_names[i], dialect);
			select_items.push_back(p.select_exprs[i] == nm ? nm : (p.select_exprs[i] + " AS " + nm));
		}
	}
	std::ostringstream s;
	EmitClauseList(s, pos, expr_col, "SELECT", p.select_hint + (p.distinct ? "DISTINCT " : ""), select_items, ", ");
	s << "\n";
	EmitClauseValue(s, pos, expr_col, "FROM", p.from.sql);
	if (p.join) {
		AppendJoin(s, *p.join, multiline_join ? "\n" + string(pos, ' ') : " ");
	}
	if (!p.where_conds.empty()) {
		vector<string> w;
		for (const auto &c : p.where_conds) {
			w.push_back("(" + c + ")");
		}
		s << "\n";
		EmitClauseList(s, pos, expr_col, "WHERE", "", w, " AND ");
	}
	if (!p.group_by.empty()) {
		s << "\n";
		EmitClauseValue(s, pos, expr_col, "GROUP BY", p.group_by);
	}
	if (!p.having_conds.empty()) {
		vector<string> h;
		for (const auto &c : p.having_conds) {
			h.push_back("(" + c + ")");
		}
		s << "\n";
		EmitClauseList(s, pos, expr_col, "HAVING", "", h, " AND ");
	}
	const vector<string> pretty_order_items = GuardOrdinalOrderItems(p.order_items, dialect);
	if (!pretty_order_items.empty()) {
		s << "\n";
		EmitClauseList(s, pos, expr_col, "ORDER BY", "", pretty_order_items, ", ");
	}
	if (!p.limit.empty()) {
		s << "\n";
		EmitClauseValue(s, pos, expr_col, "LIMIT", p.limit);
	}
	if (!p.offset.empty()) {
		s << "\n";
		EmitClauseValue(s, pos, expr_col, "OFFSET", p.offset);
	}
	return s.str();
}

static bool SupportsMaterializedCte(SqlDialect dialect) {
	return dialect == SqlDialect::DUCKDB || dialect == SqlDialect::POSTGRES;
}

void AppendColumnAliases(std::ostringstream &s, const vector<string> &cols, size_t col) {
	if (cols.empty()) {
		return;
	}
	vector<string> quoted;
	quoted.reserve(cols.size());
	for (const auto &name : cols) {
		quoted.push_back(QuoteIdentifier(name));
	}
	s << " (";
	col += 2;
	AppendWrapped(s, col, quoted, ", ", col);
	s << ")";
}

/// Pretty-print a CTE header: "<name> (<wrapped column list>) AS [MATERIALIZED] (".
string RenderCteHeader(const string &name, const vector<string> &cols, bool materialized, SqlDialect dialect,
                       idx_t indent = 0) {
	std::ostringstream s;
	s << name;
	AppendColumnAliases(s, cols, indent + name.size());
	s << (materialized && SupportsMaterializedCte(dialect) ? " AS MATERIALIZED (" : " AS (");
	return s.str();
}

/// Visit every SQL fragment of a SelectParts; only FROM starts with a relation.
template <class CALLBACK>
void VisitSelectFragments(SelectParts &p, CALLBACK &&callback) {
	for (auto &e : p.select_exprs) {
		callback(e, false);
	}
	callback(p.select_hint, false);
	VisitSelectSources(p, [&](SelectSource &source) { callback(source.sql, true); });
	if (p.join) {
		callback(p.join->condition, false);
	}
	for (auto &c : p.where_conds) {
		callback(c, false);
	}
	callback(p.group_by, false);
	for (auto &c : p.having_conds) {
		callback(c, false);
	}
	for (auto &o : p.order_items) {
		callback(o, false);
	}
	callback(p.limit, false);
	callback(p.offset, false);
}

/// Apply a column-token rename map to every SQL fragment.
void RenameParts(SelectParts &p, const unordered_map<string, string> &m, SqlDialect dialect) {
	if (m.empty()) {
		return;
	}
	VisitSelectFragments(p, [&](string &fragment, bool) { fragment = SubstituteColumnTokens(fragment, m, dialect); });
}

struct CteRead {
	string name;
	bool is_source = false;
};

struct PreparedCte {
	CteNode *node;
	bool has_select_parts;
	bool materialized;
	SelectParts select_parts;
	string body;
	vector<CteRead> reads;
};

string BuildReuseSignature(const CteNode &node, SelectParts parts, SqlDialect dialect) {
	unordered_map<string, string> output_names;
	for (idx_t i = 0; i < node.cte_column_list.size(); i++) {
		output_names[node.cte_column_list[i]] = "__lpts_output_" + std::to_string(i);
	}
	RenameParts(parts, output_names, dialect);
	return std::to_string(node.cte_column_list.size()) + "\n" + RenderSelectPretty(parts, {}, 0, dialect);
}

string BuildReuseSignature(const CteNode &node, const string &body) {
	return std::to_string(node.cte_column_list.size()) + "\n" + body;
}

vector<CteRead> CollectCteReads(const PreparedCte &entry, SqlDialect dialect) {
	vector<CteRead> reads;
	if (entry.has_select_parts) {
		VisitSelectSources(entry.select_parts, [&](const SelectSource &source) {
			if (source.is_cte) {
				reads.push_back({source.sql, true});
			}
		});
		for (const auto &name : entry.select_parts.additional_cte_reads) {
			reads.push_back({name});
		}
	} else {
		for (auto &name : entry.node->CteReads(dialect)) {
			reads.push_back({std::move(name)});
		}
	}
	return reads;
}

template <class CALLBACK>
void VisitIdentifierTokenPositions(const string &sql, CALLBACK &&callback) {
	for (idx_t i = 0; i < sql.size();) {
		idx_t end;
		if (TryReadSkippableSqlSpan(sql, i, end)) {
			i = end;
			continue;
		}
		if (!IsIdentStart(sql[i])) {
			i++;
			continue;
		}
		const idx_t start = i++;
		while (i < sql.size() && IsIdentPart(sql[i])) {
			i++;
		}
		callback(sql.substr(start, i - start), start, i);
	}
}

enum class CteReferenceKind : uint8_t { QUALIFIER, RELATION, OTHER };

/// Classify an identifier occurrence: `name.col` qualifies a column, a name right after FROM or JOIN (or at the start
/// of a FROM clause) reads the relation, and anything else (an alias, a column of the same name) is neither.
CteReferenceKind ClassifyCteReference(const string &sql, idx_t start, idx_t end, bool starts_from_clause) {
	idx_t next = end;
	while (next < sql.size() && std::isspace(static_cast<unsigned char>(sql[next]))) {
		next++;
	}
	if (next < sql.size() && sql[next] == '.') {
		return CteReferenceKind::QUALIFIER;
	}
	idx_t word_end = start;
	while (word_end > 0 && std::isspace(static_cast<unsigned char>(sql[word_end - 1]))) {
		word_end--;
	}
	if (word_end == 0) {
		return starts_from_clause ? CteReferenceKind::RELATION : CteReferenceKind::OTHER;
	}
	idx_t word_start = word_end;
	while (word_start > 0 && std::isalpha(static_cast<unsigned char>(sql[word_start - 1]))) {
		word_start--;
	}
	if (word_start > 0 && (std::isalnum(static_cast<unsigned char>(sql[word_start - 1])) ||
	                       sql[word_start - 1] == '_' || sql[word_start - 1] == '"')) {
		return CteReferenceKind::OTHER;
	}
	const string word = sql.substr(word_start, word_end - word_start);
	return word == "FROM" || word == "JOIN" ? CteReferenceKind::RELATION : CteReferenceKind::OTHER;
}

struct CteReferenceCounts {
	idx_t relation = 0;
	idx_t other = 0;
};

void CountRelationReferences(const string &sql, bool starts_from_clause, const unordered_set<string> &cte_names,
                             unordered_map<string, CteReferenceCounts> &counts) {
	VisitIdentifierTokenPositions(sql, [&](const string &token, idx_t start, idx_t end) {
		if (cte_names.find(token) == cte_names.end()) {
			return;
		}
		switch (ClassifyCteReference(sql, start, end, starts_from_clause)) {
		case CteReferenceKind::RELATION:
			counts[token].relation++;
			break;
		case CteReferenceKind::OTHER:
			counts[token].other++;
			break;
		case CteReferenceKind::QUALIFIER:
			break;
		}
	});
}

/// Replace each relation reference to a name in `derived_tables` with its derived-table SQL. Qualifiers keep working
/// because the derived table keeps the CTE name as its alias.
string SubstituteDerivedTables(const string &sql, bool starts_from_clause,
                               const unordered_map<string, string> &derived_tables) {
	string result;
	idx_t copied = 0;
	VisitIdentifierTokenPositions(sql, [&](const string &token, idx_t start, idx_t end) {
		auto entry = derived_tables.find(token);
		if (entry == derived_tables.end() ||
		    ClassifyCteReference(sql, start, end, starts_from_clause) != CteReferenceKind::RELATION) {
			return;
		}
		result.append(sql, copied, start - copied);
		result += entry->second;
		copied = end;
	});
	if (copied == 0) {
		return sql;
	}
	result.append(sql, copied, string::npos);
	return result;
}

// Keep the flat renderer's compaction for plans without local UNION or correlation scopes.
// A bespoke SQL body can only accept an aliased derived table at a verified relation position.
unordered_set<string> CompactFlatWithList(vector<PreparedCte> &prepared, const string &final_child,
                                          const unordered_map<string, idx_t> &read_counts) {
	// DuckDB binds every CTE of one WITH list as another nested plan node, so a few hundred CTEs exhaust a 1 MB
	// stack in the planner even when each CTE depends on only a handful of others. A long list therefore renders
	// each CTE read once as a derived table at that read, which nests only as deep as its real dependencies (the
	// depth boundaries above stay CTEs). DuckDB inlines a CTE read once in the same way, so the plan is unchanged.
	constexpr idx_t MAX_WITH_LIST_CTES = 64;
	unordered_set<string> derived_table_ctes;
	if (prepared.size() <= MAX_WITH_LIST_CTES) {
		return derived_table_ctes;
	}
	unordered_set<string> known_cte_names;
	for (const auto &entry : prepared) {
		known_cte_names.insert(entry.node->cte_name);
	}
	unordered_map<string, CteReferenceCounts> counts;
	for (auto &consumer : prepared) {
		if (consumer.has_select_parts) {
			VisitSelectFragments(consumer.select_parts, [&](string &fragment, bool starts_from_clause) {
				CountRelationReferences(fragment, starts_from_clause, known_cte_names, counts);
			});
		} else {
			CountRelationReferences(consumer.body, false, known_cte_names, counts);
		}
	}
	unordered_map<string, string> derived_tables;
	for (auto &entry : prepared) {
		// Dependencies come first in the list, so every derived table read here is already complete.
		if (!derived_tables.empty()) {
			if (entry.has_select_parts) {
				VisitSelectFragments(entry.select_parts, [&](string &fragment, bool starts_from_clause) {
					fragment = SubstituteDerivedTables(fragment, starts_from_clause, derived_tables);
				});
			} else {
				entry.body = SubstituteDerivedTables(entry.body, false, derived_tables);
			}
		}
		const auto &name = entry.node->cte_name;
		auto reads = read_counts.find(name);
		auto count = counts.find(name);
		if (entry.materialized || name == final_child || reads == read_counts.end() || reads->second != 1 ||
		    count == counts.end() || count->second.relation != 1 || count->second.other != 0) {
			continue;
		}
		vector<string> cols;
		for (const auto &c : entry.node->cte_column_list) {
			cols.push_back(QuoteIdentifier(c));
		}
		const auto body =
		    entry.has_select_parts ? RenderSelectPretty(entry.select_parts, {}, 0, SqlDialect::DUCKDB) : entry.body;
		string derived = "(" + body + ") AS " + name;
		if (!cols.empty()) {
			derived += " (" + VecToSeparatedList(cols) + ")";
		}
		derived_tables.emplace(name, std::move(derived));
		derived_table_ctes.insert(name);
	}
	LPTS_DEBUG_PRINT("[LPTS-CTE] Rendered " + std::to_string(derived_table_ctes.size()) + " of " +
	                 std::to_string(prepared.size()) + " CTEs as derived tables");
	return derived_table_ctes;
}

template <class RENDER_BRANCH>
string RenderUnion(const UnionNode &node, idx_t indent, RENDER_BRANCH render_branch) {
	const string keyword = node.IsUnionAll() ? "UNION ALL" : "UNION";
	const string op = indent ? "\n" + string(indent, ' ') + keyword + "\n" : " " + keyword + " ";
	std::ostringstream result;
	const auto &branches = node.Branches();
	for (idx_t i = 0; i < branches.size(); i++) {
		if (i > 0) {
			result << op;
		}
		result << render_branch(branches[i].BuildSelectParts(node.cte_column_list.size()), i);
	}
	return result.str();
}

const UnionNode *GetUnionAll(const PreparedCte &entry) {
	// Deduplication may have replaced a UnionNode's body with a plain SELECT.
	auto *node = entry.has_select_parts ? nullptr : dynamic_cast<const UnionNode *>(entry.node);
	return node && node->IsUnionAll() ? node : nullptr;
}

constexpr idx_t MAX_INLINE_CTE_DEPTH = 16;
constexpr idx_t MAX_WITH_PATH_CTES = 640;
constexpr idx_t MAX_CTE_CHAIN = 160;
constexpr idx_t MAX_SQL_NESTING = 192;

bool OpensQueryScope(const PreparedCte &entry) {
	auto *join = dynamic_cast<const JoinNode *>(entry.node);
	return GetUnionAll(entry) || (join && join->OpensSubqueryScope());
}

[[noreturn]] void ThrowSqlDepth(const string &feature, idx_t depth, idx_t max_depth) {
	ThrowLptsNotImplemented("LPTS_UNSUPPORTED_SQL_DEPTH", SqlDialect::DUCKDB, feature, std::to_string(depth),
	                        "SQL rendering", "generated query exceeds the depth limit of " + std::to_string(max_depth));
}

// CTE bodies and UNION ALL arms each have their own lexical scope. Place definitions bottom-up
// in dependency order after visiting consumers in reverse order. A definition belongs in the
// nearest common scope of its consumers, so readers in separate arms share one definition.
class QueryScopes {
	struct Scope {
		idx_t parent = 0;
		idx_t depth = 0;
		bool local = false;
		vector<idx_t> definitions;
	};

	vector<Scope> scopes;
	vector<idx_t> owners;
	vector<idx_t> branch_starts;
	vector<bool> source_use;
	vector<bool> inlined;
	unordered_map<string, idx_t> entries;

	idx_t CommonScope(idx_t a, idx_t b) const {
		while (a != b) {
			if (scopes[a].depth >= scopes[b].depth) {
				a = scopes[a].parent;
			} else {
				b = scopes[b].parent;
			}
		}
		return a;
	}

	void AddUse(const string &name, idx_t scope, bool is_source = false) {
		auto it = entries.find(name);
		if (it == entries.end()) {
			return;
		}
		auto i = it->second;
		if (owners[i] == DConstants::INVALID_INDEX) {
			owners[i] = scope;
			source_use[i] = is_source;
		} else {
			owners[i] = CommonScope(owners[i], scope);
			source_use[i] = false;
		}
	}

public:
	QueryScopes(const vector<PreparedCte> &prepared, const string &final_child,
	            const unordered_map<string, idx_t> &read_counts, bool enable, bool can_inline,
	            const unordered_set<string> &derived_table_ctes)
	    : scopes(enable ? prepared.size() + 1 : 1), owners(prepared.size(), DConstants::INVALID_INDEX),
	      branch_starts(prepared.size(), 0), source_use(prepared.size(), false), inlined(prepared.size(), false) {
		if (!enable) {
			for (idx_t i = 0; i < prepared.size(); i++) {
				if (!derived_table_ctes.count(prepared[i].node->cte_name)) {
					scopes[0].definitions.push_back(i);
				}
			}
			return;
		}
		for (idx_t i = 0; i < prepared.size(); i++) {
			entries.emplace(prepared[i].node->cte_name, i);
		}
		AddUse(final_child, 0);
		for (idx_t i = prepared.size(); i-- > 0;) {
			const auto &entry = prepared[i];
			const idx_t body = Body(i);
			auto owner = owners[i];
			if (owner == DConstants::INVALID_INDEX) {
				owner = 0;
			}
			while (owner != 0 && scopes[owner].depth >= MAX_INLINE_CTE_DEPTH) {
				owner = scopes[owner].parent;
			}
			if (!scopes[owner].local) {
				owner = 0;
			}
			scopes[body] = {owner, scopes[owner].depth + 1, owner != 0 || OpensQueryScope(entry), {}};
			auto reads = read_counts.find(entry.node->cte_name);
			inlined[i] = owner != 0 && owner == owners[i] && can_inline && source_use[i] && entry.has_select_parts &&
			             !entry.materialized && reads != read_counts.end() && reads->second == 1;
			owners[i] = owner;
			if (!inlined[i]) {
				scopes[owner].definitions.push_back(i);
			}

			if (auto *setop = GetUnionAll(entry)) {
				branch_starts[i] = scopes.size();
				for (const auto &branch : setop->Branches()) {
					const auto branch_scope = scopes.size();
					scopes.push_back({body, scopes[body].depth + 1, true, {}});
					AddUse(branch.cte_name, branch_scope, true);
				}
			} else {
				for (const auto &read : entry.reads) {
					AddUse(read.name, body, read.is_source);
				}
			}
		}
		for (auto &scope : scopes) {
			std::reverse(scope.definitions.begin(), scope.definitions.end());
		}
	}

	static idx_t Body(idx_t index) {
		return index + 1;
	}

	idx_t BranchStart(idx_t index) const {
		return branch_starts[index];
	}

	const vector<idx_t> &Definitions(idx_t scope) const {
		return scopes[scope].definitions;
	}

	bool Scoped() const {
		return scopes.size() > 1;
	}

	optional_idx InlineSource(const string &name) const {
		auto it = entries.find(name);
		return it != entries.end() && inlined[it->second] ? optional_idx(it->second) : optional_idx();
	}

	void InlineFinal() {
		scopes[0].definitions.pop_back();
	}

	void CheckDepth(const vector<PreparedCte> &prepared, idx_t enclosing_ctes) const {
		// DuckDB binds a WITH scope as nested plan nodes, including independent siblings.
		// It also binds referenced definitions lazily, so narrow scopes can still form a long chain.
		// Calibrated against a 1 MiB stack with independent definitions and linear CTE dependencies.
		if (prepared.size() + enclosing_ctes > MAX_WITH_PATH_CTES) {
			for (idx_t scope = 0; scope < scopes.size(); scope++) {
				idx_t path_ctes = scopes[scope].definitions.size() + enclosing_ctes;
				for (idx_t parent = scope; parent != 0;) {
					parent = scopes[parent].parent;
					path_ctes += scopes[parent].definitions.size();
				}
				if (path_ctes > MAX_WITH_PATH_CTES) {
					ThrowSqlDepth("WITH scope", path_ctes, MAX_WITH_PATH_CTES);
				}
			}
		}
		if (prepared.size() + enclosing_ctes > MAX_CTE_CHAIN) {
			unordered_map<string, idx_t> depths;
			for (const auto &entry : prepared) {
				idx_t depth = 1;
				for (const auto &read : entry.reads) {
					auto dependency = depths.find(read.name);
					if (dependency != depths.end()) {
						depth = std::max(depth, dependency->second + 1);
					}
				}
				if (depth + enclosing_ctes > MAX_CTE_CHAIN) {
					ThrowSqlDepth("CTE dependency", depth + enclosing_ctes, MAX_CTE_CHAIN);
				}
				depths.emplace(entry.node->cte_name, depth);
			}
		}
	}
};

vector<string> RenamedColumns(const CteNode &node, const unordered_map<string, string> &rename, SqlDialect dialect) {
	vector<string> cols;
	cols.reserve(node.cte_column_list.size());
	for (const auto &col : node.cte_column_list) {
		cols.push_back(SubstituteColumnTokens(col, rename, dialect));
	}
	return cols;
}

class QueryRenderer {
	const vector<PreparedCte> &prepared;
	const QueryScopes &scopes;
	const unordered_map<string, string> &rename;
	SqlDialect dialect;

	string Select(SelectParts parts, idx_t indent, const vector<string> &names = {}, bool multiline = false) const {
		RenameParts(parts, rename, dialect);
		if (scopes.Scoped()) {
			VisitSelectSources(parts, [&](SelectSource &input) {
				if (!input.is_cte) {
					return;
				}
				auto producer = scopes.InlineSource(input.sql);
				if (!producer.IsValid()) {
					return;
				}
				const auto i = producer.GetIndex();
				const auto &node = *prepared[i].node;
				const string alias = ") AS " + node.cte_name;
				std::ostringstream source;
				source << "(\n" << Body(i, indent + INDENT_WIDTH) << "\n" << string(indent, ' ') << alias;
				AppendColumnAliases(source, RenamedColumns(node, rename, dialect), indent + alias.size());
				input = {source.str()};
			});
		}
		return RenderSelectPretty(parts, names, indent, dialect, multiline);
	}

	string Body(idx_t i, idx_t indent, const vector<string> &names = {}) const {
		std::ostringstream out;
		if (scopes.Scoped()) {
			Definitions(out, QueryScopes::Body(i), indent);
		}
		const auto &entry = prepared[i];
		if (entry.has_select_parts) {
			out << Select(entry.select_parts, indent, names, scopes.Scoped() && indent > INDENT_WIDTH);
		} else if (auto start = scopes.BranchStart(i)) {
			out << RenderUnion(*GetUnionAll(entry), indent, [&](SelectParts arm, idx_t branch) {
				auto scope = start + branch;
				if (scopes.Definitions(scope).empty()) {
					return Select(std::move(arm), indent);
				}
				std::ostringstream sql;
				const auto pad = string(indent, ' ');
				sql << pad << "(\n";
				Definitions(sql, scope, indent + INDENT_WIDTH);
				sql << Select(std::move(arm), indent + INDENT_WIDTH) << "\n" << pad << ")";
				return sql.str();
			});
		} else {
			out << string(indent, ' ') << SubstituteColumnTokens(entry.body, rename, dialect);
		}
		return out.str();
	}

public:
	QueryRenderer(const vector<PreparedCte> &prepared, const QueryScopes &scopes,
	              const unordered_map<string, string> &rename, SqlDialect dialect)
	    : prepared(prepared), scopes(scopes), rename(rename), dialect(dialect) {
	}

	void Definitions(std::ostringstream &out, idx_t scope, idx_t indent, bool recursive = false) const {
		const auto &definitions = scopes.Definitions(scope);
		if (definitions.empty()) {
			return;
		}
		const string pad(indent, ' ');
		out << pad << (recursive ? "WITH RECURSIVE" : "WITH") << "\n";
		for (idx_t n = 0; n < definitions.size(); n++) {
			const auto i = definitions[n];
			const auto &entry = prepared[i];
			const auto cols = RenamedColumns(*entry.node, rename, dialect);
			out << pad << RenderCteHeader(entry.node->cte_name, cols, entry.materialized, dialect, indent) << "\n";
			// Feldera validates projection names before applying positional CTE aliases.
			const bool name_outputs = dialect == SqlDialect::FELDERA && dynamic_cast<ProjectNode *>(entry.node);
			out << Body(i, indent + INDENT_WIDTH, name_outputs ? cols : vector<string>());
			out << "\n" << pad << (n + 1 < definitions.size() ? "),\n" : ")\n");
		}
	}

	string FinalSelect(SelectParts parts, const vector<string> &names) const {
		return Select(std::move(parts), 0, names);
	}
};

// Walk the parsed statement before binding. Expression trees can be deep without parentheses,
// and recursive steps can contain copied SQL fragments with their own WITH clauses.
class ParsedQueryDepth {
	struct Scope {
		idx_t parent = 0;
		idx_t parent_visible = 0;
		identifier_map_t<idx_t> definitions;
	};
	struct Context {
		idx_t scope = 0;
		idx_t visible = 0;
		idx_t with_depth = 0;
		optional_idx owner;
		idx_t expression_depth = 0;
	};
	struct Definition {
		optional_idx enclosing;
		bool recursive;
		vector<idx_t> reads;
	};
	struct Task {
		std::variant<QueryNode *, TableRef *, ParsedExpression *> node;
		Context context;
	};

	vector<Scope> scopes = vector<Scope>(1);
	vector<Definition> definitions;
	vector<Task> pending;
	const bool check_cte_depth;

	template <class NODE>
	void Add(NODE *node, Context context) {
		if (node) {
			pending.push_back({node, context});
		}
	}

	void AddExpressions(vector<unique_ptr<ParsedExpression>> &expressions, Context context) {
		for (auto &expression : expressions) {
			Add(expression.get(), context);
		}
	}

	bool IsRecursiveRead(idx_t producer, idx_t consumer) const {
		if (definitions[producer].recursive) {
			for (auto enclosing = optional_idx(consumer); enclosing.IsValid();) {
				if (enclosing.GetIndex() == producer) {
					return true;
				}
				enclosing = definitions[enclosing.GetIndex()].enclosing;
			}
		}
		return false;
	}

	void AddRead(const QualifiedName &name, Context context) {
		if (!context.owner.IsValid() || name.Path().size() != 1) {
			return;
		}
		const auto owner = context.owner.GetIndex();
		while (context.scope != 0) {
			const auto &scope = scopes[context.scope];
			auto read = scope.definitions.find(name.Name());
			if (read != scope.definitions.end() && read->second < context.visible) {
				if (!IsRecursiveRead(read->second, owner)) {
					definitions[owner].reads.push_back(read->second);
				}
				return;
			}
			context.scope = scope.parent;
			context.visible = scope.parent_visible;
		}
	}

	void Visit(QueryNode &node, Context context) {
		auto &with = node.cte_map.map;
		if (!check_cte_depth) {
			for (auto &definition : with) {
				Add(definition.second->query_node.get(), context);
			}
		} else if (!with.empty()) {
			context.with_depth += with.size();
			if (context.with_depth > MAX_WITH_PATH_CTES) {
				ThrowSqlDepth("WITH scope", context.with_depth, MAX_WITH_PATH_CTES);
			}
			scopes.push_back({context.scope, context.visible, {}});
			context.scope = scopes.size() - 1;
			for (auto &definition : with) {
				const auto owner = definitions.size();
				auto *query = definition.second->query_node.get();
				const bool recursive = query->type == QueryNodeType::RECURSIVE_CTE_NODE;
				scopes.back().definitions.emplace(definition.first, owner);
				definitions.push_back({context.owner, recursive, {}});
				// A definition can read preceding siblings and its own recursive working table.
				auto definition_context = context;
				definition_context.visible = owner + recursive;
				definition_context.owner = optional_idx(owner);
				Add(query, definition_context);
			}
			context.visible = definitions.size();
		}
		if (node.type == QueryNodeType::SELECT_NODE) {
			auto &select = node.Cast<SelectNode>();
			Add(select.from_table.get(), context);
			Add(select.where_clause.get(), context);
			Add(select.having.get(), context);
			Add(select.qualify.get(), context);
			AddExpressions(select.select_list, context);
			AddExpressions(select.groups.group_expressions, context);
		} else if (node.type == QueryNodeType::SET_OPERATION_NODE) {
			for (auto &child : node.Cast<SetOperationNode>().children) {
				Add(child.get(), context);
			}
		} else if (node.type == QueryNodeType::RECURSIVE_CTE_NODE) {
			auto &recursive = node.Cast<RecursiveCTENode>();
			Add(recursive.left.get(), context);
			Add(recursive.right.get(), context);
			AddExpressions(recursive.key_targets, context);
		} else if (node.type == QueryNodeType::INSERT_QUERY_NODE) {
			auto &insert = node.Cast<InsertQueryNode>();
			// DuckDB stores direct VALUES inside this SELECT as an ExpressionListRef.
			if (insert.select_statement) {
				Add(insert.select_statement->node.get(), context);
			}
			AddExpressions(insert.returning_list, context);
			if (insert.on_conflict_info) {
				auto &conflict = *insert.on_conflict_info;
				Add(conflict.condition.get(), context);
				if (conflict.set_info) {
					AddExpressions(conflict.set_info->expressions, context);
					Add(conflict.set_info->condition.get(), context);
				}
			}
		}
		ParsedExpressionIterator::EnumerateQueryNodeModifiers(
		    node, [&](unique_ptr<ParsedExpression> &expression) { Add(expression.get(), context); });
	}

	void Visit(TableRef &ref, Context context) {
		switch (ref.type) {
		case TableReferenceType::BASE_TABLE: {
			auto &base = ref.Cast<BaseTableRef>();
			AddRead(base.GetQualifiedName(), context);
			if (base.at_clause) {
				Add(base.at_clause->Expression().get(), context);
			}
			break;
		}
		case TableReferenceType::SUBQUERY:
			Add(ref.Cast<SubqueryRef>().subquery->node.get(), context);
			break;
		case TableReferenceType::JOIN: {
			auto &join = ref.Cast<JoinRef>();
			Add(join.left.get(), context);
			Add(join.right.get(), context);
			Add(join.condition.get(), context);
			Add(join.ranking_expression.get(), context);
			AddExpressions(join.duplicate_eliminated_columns, context);
			break;
		}
		case TableReferenceType::TABLE_FUNCTION: {
			auto &function = ref.Cast<TableFunctionRef>();
			Add(function.function.get(), context);
			if (function.subquery) {
				Add(function.subquery->node.get(), context);
			}
			break;
		}
		case TableReferenceType::PIVOT: {
			auto &pivot = ref.Cast<PivotRef>();
			Add(pivot.source.get(), context);
			AddExpressions(pivot.aggregates, context);
			for (auto &column : pivot.pivots) {
				AddExpressions(column.pivot_expressions, context);
				Add(column.subquery.get(), context);
				for (auto &entry : column.entries) {
					Add(entry.expr.get(), context);
				}
			}
			break;
		}
		case TableReferenceType::SHOW_REF:
			Add(ref.Cast<ShowRef>().query.get(), context);
			break;
		default:
			ParsedExpressionIterator::EnumerateTableRefChildren(
			    ref, [&](unique_ptr<ParsedExpression> &expression) { Add(expression.get(), context); });
			break;
		}
	}

	void Visit(ParsedExpression &expression, Context context) {
		if (++context.expression_depth > MAX_SQL_NESTING) {
			ThrowSqlDepth("expression tree", context.expression_depth, MAX_SQL_NESTING);
		}
		if (expression.GetExpressionClass() == ExpressionClass::SUBQUERY) {
			Add(expression.Cast<SubqueryExpression>().Subquery()->node.get(), context);
		}
		for (auto &child : expression.ChildrenMutable()) {
			Add(child.get(), context);
		}
	}

	void CheckDependencies() const {
		vector<vector<idx_t>> consumers(definitions.size());
		vector<idx_t> remaining_reads;
		vector<idx_t> ready;
		for (idx_t owner = 0; owner < definitions.size(); owner++) {
			const auto &reads = definitions[owner].reads;
			remaining_reads.push_back(reads.size());
			if (reads.empty()) {
				ready.push_back(owner);
			}
			for (auto producer : reads) {
				consumers[producer].push_back(owner);
			}
		}
		vector<idx_t> depths(definitions.size(), 1);
		for (idx_t next = 0; next < ready.size(); next++) {
			const auto producer = ready[next];
			for (auto consumer : consumers[producer]) {
				depths[consumer] = MaxValue(depths[consumer], depths[producer] + 1);
				if (depths[consumer] > MAX_CTE_CHAIN) {
					ThrowSqlDepth("CTE dependency", depths[consumer], MAX_CTE_CHAIN);
				}
				if (--remaining_reads[consumer] == 0) {
					ready.push_back(consumer);
				}
			}
		}
	}

public:
	explicit ParsedQueryDepth(bool check_cte_depth) : check_cte_depth(check_cte_depth) {
	}

	void Check(QueryNode &root) {
		Add(&root, {});
		while (!pending.empty()) {
			auto task = pending.back();
			pending.pop_back();
			std::visit([&](auto *node) { Visit(*node, task.context); }, task.node);
		}
		if (check_cte_depth) {
			CheckDependencies();
		}
	}
};

} // namespace

void CheckLptsParsedQueryDepth(SQLStatement &statement, bool check_cte_depth) {
	if (statement.type == StatementType::SELECT_STATEMENT) {
		ParsedQueryDepth(check_cte_depth).Check(*statement.Cast<SelectStatement>().node);
	} else if (statement.type == StatementType::INSERT_STATEMENT) {
		ParsedQueryDepth(check_cte_depth).Check(*statement.Cast<InsertStatement>().node);
	}
}

void CheckLptsSqlNesting(const string &sql) {
	// Opaque SQL fragments (e.g. recursive steps and scalar expressions) can contain
	// nesting that is invisible in the relation graph.
	idx_t delimiter_depth = 0;
	idx_t case_depth = 0;
	for (const auto &token : Parser::Tokenize(sql)) {
		const auto i = token.start;
		if (token.type == SimplifiedTokenType::SIMPLIFIED_TOKEN_OPERATOR) {
			const auto delimiter = sql[i];
			if (delimiter == '(' || delimiter == '[' || delimiter == '{') {
				delimiter_depth++;
			} else if (delimiter_depth > 0 && (delimiter == ')' || delimiter == ']' || delimiter == '}')) {
				delimiter_depth--;
			}
		} else if (token.type == SimplifiedTokenType::SIMPLIFIED_TOKEN_KEYWORD) {
			if (MatchesKeywordAt(sql, i, "case")) {
				case_depth++;
			} else if (case_depth && MatchesKeywordAt(sql, i, "end")) {
				case_depth--;
			}
		}
		if (delimiter_depth + case_depth > MAX_SQL_NESTING) {
			ThrowSqlDepth("SQL nesting", delimiter_depth + case_depth, MAX_SQL_NESTING);
		}
	}
}

//------------------------------------------------------------------------------
// ToQuery() implementations for each IR node type.
// Each returns the SQL fragment for its CTE body (the part inside AS (...)).
//------------------------------------------------------------------------------

/// FinalReadNode: the closing SELECT that renames CTE columns back to their
/// original names (e.g. "SELECT t2_name AS name FROM projection_2").
string FinalReadNode::ToQuery(SqlDialect dialect) {
	const size_t col_count = final_column_list.size();
	if (child_cte_column_list.size() != col_count) {
		throw InternalException("LPTS: Size mismatch between column lists");
	}
	vector<string> merged_list;
	// Assign the final column names to the CTE column names. Format: "cte_col AS final_col".
	merged_list.reserve(col_count);
	for (size_t i = 0; i < final_column_list.size(); ++i) {
		string final_name = DialectQuoteIdent(final_column_list[i], dialect);
		// A redundant "x AS x" (when the column already matches the final name) is collapsed
		// globally in CteList::ToQuery via SwallowSelfAlias.
		merged_list.emplace_back(child_cte_column_list[i] + " AS " + final_name);
	}
	std::ostringstream sql_str;
	sql_str << "SELECT ";
	sql_str << VecToSeparatedList(std::move(merged_list));
	sql_str << " FROM ";
	sql_str << child_cte_name;
	return sql_str.str();
}

string InsertNode::ToQuery(SqlDialect dialect) {
	stringstream insert_str;
	insert_str << "INSERT ";
	switch (action_type) {
	case OnConflictAction::THROW:
		break;
	case OnConflictAction::REPLACE:
	case OnConflictAction::UPDATE:
		if (dialect == SqlDialect::POSTGRES) {
			// PostgreSQL ON CONFLICT DO UPDATE requires explicit conflict columns and SET
			// clauses — metadata not available at this stage. Surface as an error.
			throw NotImplementedException(
			    "LPTS_UNSUPPORTED_DIALECT_FEATURE: POSTGRES OR REPLACE / OR UPDATE conflict action requires "
			    "ON CONFLICT (columns) DO UPDATE SET ... syntax. "
			    "Explicit conflict columns are not available in the logical plan. "
			    "Use ON CONFLICT DO NOTHING or handle conflict resolution at the application level.");
		}
		insert_str << "OR REPLACE ";
		break;
	case OnConflictAction::NOTHING:
		if (dialect != SqlDialect::POSTGRES) {
			insert_str << "OR IGNORE ";
		}
		break;
	default:
		ThrowLptsNotImplemented("LPTS_UNSUPPORTED_OPERATOR", dialect, "on_conflict_action",
		                        EnumUtil::ToString(action_type), "InsertNode",
		                        "ON CONFLICT action is not implemented by LPTS");
	}
	insert_str << "INTO ";
	insert_str << target_table;
	insert_str << " SELECT * FROM ";
	insert_str << child_cte_name;
	if (dialect == SqlDialect::POSTGRES && action_type == OnConflictAction::NOTHING) {
		insert_str << " ON CONFLICT DO NOTHING";
	}
	return insert_str.str();
}

string CteNode::ToCteQuery(SqlDialect dialect) {
	std::ostringstream cte_str;
	cte_str << cte_name;
	if (!cte_column_list.empty()) {
		cte_str << " (";
		cte_str << VecToSeparatedList(cte_column_list);
		cte_str << ")";
	}
	cte_str << (materialized && SupportsMaterializedCte(dialect) ? " AS MATERIALIZED (" : " AS (");
	cte_str << this->ToQuery(dialect);
	cte_str << ")";
	return cte_str.str();
}

bool CteNode::SelectListAndTail(SqlDialect dialect, vector<string> &items, string &tail, bool &distinct) const {
	SelectParts p;
	if (!BuildSelectParts(dialect, p)) {
		return false;
	}
	items = p.select_exprs;
	distinct = p.distinct;
	tail = RenderTail(p, dialect);
	return true;
}

vector<string> GetNode::CteReads(SqlDialect dialect) const {
	if (is_cte_ref) {
		return {table_name};
	}
	if (catalog.empty() && !snapshot && !input_cte_name.empty()) {
		return {input_cte_name};
	}
	return {};
}

string GetNode::ToQuery(SqlDialect dialect) {
	std::ostringstream get_str;
	get_str << "SELECT ";
	if (column_names.empty()) {
		get_str << "*";
	} else if (GetNodeColumnsAreExpressions(table_name)) {
		get_str << VecToSeparatedList(column_names);
	} else {
		get_str << VecToSeparatedList(RenderGetSelectColumns(column_names, column_is_expression, dialect));
	}
	get_str << " FROM ";
	if (!catalog.empty()) {
		// Fully-qualified: catalog.schema.table (DuckDB / Spark dialect)
		get_str << DialectQualifiedTableName(catalog, schema_path, table_name, dialect)
		        << RenderSnapshotSuffix(snapshot.get(), dialect);
	} else if (snapshot) {
		get_str << DialectQuoteIdent(table_name, dialect) << RenderSnapshotSuffix(snapshot.get(), dialect);
	} else {
		// A TABLE-argument function: the child CTE is the function's argument, not a lateral input.
		const size_t table_arg_pos = table_name.find("%LPTS_TABLE_ARG%");
		if (table_arg_pos != string::npos && !input_cte_name.empty()) {
			string fn = table_name;
			fn.replace(table_arg_pos, string("%LPTS_TABLE_ARG%").size(), "(SELECT * FROM " + input_cte_name + ")");
			get_str << fn;
		} else {
			if (!input_cte_name.empty()) {
				get_str << input_cte_name << ", ";
			}
			// Unqualified: table function or simple table name
			get_str << table_name;
		}
		// For table functions, add column aliases so renamed columns resolve correctly.
		// Skip for DuckLake functions — the _tf alias mismatches when virtual columns
		// (snapshot_id, rowid) are in the SELECT but not in the function's output schema.
		if (table_name.find('(') != string::npos && table_name != "(SELECT 1)" && !column_names.empty() &&
		    table_name.find("ducklake_table_") == string::npos) {
			vector<string> table_function_columns;
			if (!table_function_alias.empty()) {
				// Output-ordered alias (read_csv/read_parquet/range/...): names every output column at its
				// true position so the SELECT (which references the names) resolves correctly.
				for (const string &name : table_function_alias) {
					table_function_columns.push_back(DialectQuoteIdent(name, dialect));
				}
			} else {
				idx_t alias_count = table_function_output_count == DConstants::INVALID_INDEX
				                        ? column_names.size()
				                        : table_function_output_count;
				for (idx_t i = 0; i < alias_count && i < column_names.size(); i++) {
					table_function_columns.push_back(DialectQuoteIdent(column_names[i], dialect));
				}
			}
			get_str << " _tf(" << VecToSeparatedList(table_function_columns) << ")";
		}
	}
	if (!table_filters.empty()) {
		get_str << " WHERE ";
		get_str << VecToSeparatedList(table_filters, " AND ");
	}
	return get_str.str();
}

bool GetNode::BuildSelectParts(SqlDialect dialect, SelectParts &out) const {
	// Only the simple physical-table case (explicit columns, no table function / "(SELECT 1)" /
	// table-function input CTE). Everything else keeps GetNode::ToQuery's single-line rendering.
	if (column_names.empty() || GetNodeColumnsAreExpressions(table_name) || !input_cte_name.empty() ||
	    table_name.find('(') != string::npos) {
		return false;
	}
	out.select_exprs = RenderGetSelectColumns(column_names, column_is_expression, dialect);
	out.from.sql = catalog.empty() ? (snapshot ? DialectQuoteIdent(table_name, dialect) : table_name)
	                               : DialectQualifiedTableName(catalog, schema_path, table_name, dialect);
	out.from.sql += RenderSnapshotSuffix(snapshot.get(), dialect);
	out.from.is_cte = is_cte_ref;
	out.where_conds = table_filters; // already complete conditions; the renderer wraps each in parens
	return true;
}

bool FilterNode::BuildSelectParts(SqlDialect dialect, SelectParts &out) const {
	(void)dialect;
	// Use explicit column list so COLUMN_LIFETIME projection_map pruning is
	// respected: SELECT * would expose more columns than the CTE header declares.
	out.select_exprs = cte_column_list;
	out.from = {child_cte_name, true};
	out.where_conds = conditions;
	return true;
}

string FilterNode::ToQuery(SqlDialect dialect) {
	vector<string> items;
	string tail;
	bool distinct;
	SelectListAndTail(dialect, items, tail, distinct);
	return "SELECT " + VecToSeparatedList(items) + tail;
}

bool ProjectNode::BuildSelectParts(SqlDialect dialect, SelectParts &out) const {
	(void)dialect;
	if (column_names.empty()) {
		return false; // SELECT * — cannot positionally alias.
	}
	out.select_exprs = column_names;
	out.from = {child_cte_name, true};
	return true;
}

vector<string> ProjectNode::CteReads(SqlDialect dialect) const {
	return {child_cte_name};
}

string ProjectNode::ToQuery(SqlDialect dialect) {
	vector<string> items;
	string tail;
	bool distinct;
	if (SelectListAndTail(dialect, items, tail, distinct)) {
		return "SELECT " + VecToSeparatedList(items) + tail;
	}
	return "SELECT * FROM " + child_cte_name;
}

bool AggregateNode::BuildSelectParts(SqlDialect dialect, SelectParts &out) const {
	(void)dialect;
	out.select_exprs.reserve(group_by_columns.size() + aggregate_expressions.size());
	for (const auto &g : group_by_columns) {
		out.select_exprs.push_back(g);
	}
	for (const auto &a : aggregate_expressions) {
		out.select_exprs.push_back(a);
	}
	out.from = {child_cte_name, true};
	out.group_by = group_by_clause;
	return true;
}

string AggregateNode::ToQuery(SqlDialect dialect) {
	vector<string> items;
	string tail;
	bool distinct;
	SelectListAndTail(dialect, items, tail, distinct);
	return "SELECT " + VecToSeparatedList(items) + tail;
}

string JoinNode::SparkBroadcastHint(SqlDialect dialect) const {
	if (dialect != SqlDialect::SPARK || (!broadcast_left && !broadcast_right)) {
		return "";
	}
	vector<string> hints;
	if (broadcast_left) {
		hints.push_back("BROADCAST(" + left_cte_name + ")");
	}
	if (broadcast_right) {
		hints.push_back("BROADCAST(" + right_cte_name + ")");
	}
	return "/*+ " + VecToSeparatedList(hints) + " */ ";
}

bool JoinNode::UsesNativeMark(SqlDialect dialect) const {
	return dialect == SqlDialect::DUCKDB && !mark_expression.empty() && native_mark_syntax_supported;
}

bool JoinNode::UsesDisjunctiveMembership() const {
	return mark_membership_comparisons.size() > 1 && !mark_join_has_equality;
}

vector<string> JoinNode::CteReads(SqlDialect dialect) const {
	if (!mark_expression.empty() && !UsesNativeMark(dialect) &&
	    (UsesDisjunctiveMembership() || !mark_membership_conditions.empty())) {
		return {left_cte_name, right_cte_name, right_cte_name};
	}
	return {left_cte_name, right_cte_name};
}

string JoinNode::ToQuery(SqlDialect dialect) {
	if (is_asof) {
		RequireDuckDBDialect(dialect, "JoinNode", "ASOF JOIN");
		if (join_type != JoinType::INNER && join_type != JoinType::LEFT) {
			throw NotImplementedException("LPTS_UNSUPPORTED_JOIN_TYPE: ASOF join type %s is not implemented",
			                              EnumUtil::ToString(join_type));
		}
	}
	// DuckDB exposes MARK joins directly. Preserve that operator instead of reconstructing its three-valued
	// result from EXISTS/NULL tests: the reconstruction cannot observe nested NULLs in STRUCT/LIST comparison
	// values and therefore changes DuckDB's native comparison semantics. Other dialects keep the portable
	// lowering below because they do not have DuckDB's JOIN BY (TYPE MARK) syntax.
	if (UsesNativeMark(dialect)) {
		vector<string> select_cols = select_expressions.empty() ? cte_column_list : select_expressions;
		if (select_cols.empty()) {
			throw InternalException("LPTS: MARK join has no output columns");
		}
		select_cols.back() = "__mark_join_marker";
		return "SELECT " + VecToSeparatedList(select_cols) + " FROM " + left_cte_name + " JOIN BY (TYPE MARK) " +
		       right_cte_name + " ON " + JoinConditionsToSQL(join_conditions);
	}
	// IN/ANY/ALL mark join, single NULL-propagating comparison (keys captured): render as a correlated
	// EXISTS in the SELECT. This produces exactly one row per LHS row (a LEFT join on an inequality could
	// match several RHS rows and multiply the LHS row, which is wrong for the IN/ANY directions that keep
	// the mark), and builds a 3-valued mark: TRUE if a row matches; else NULL if the comparison is
	// indeterminate (the RHS key has a NULL, or the LHS key is NULL and the RHS is non-empty); else FALSE.
	// Multi-condition mark join with NO equality condition: executed as a nested-loop join whose
	// conditions match INDEPENDENTLY — found iff ANY condition matches ANY rhs row (e.g. the decomposed
	// row `!=` of `x != ANY(...)` / `= ALL(...)`, where per-row OR distributes over the existential).
	// NULL semantics mirror PhysicalJoin::ConstructMarkJoinResult: a NULL in any LHS key → NULL (this
	// overrides a match); else found → TRUE; else a NULL in any RHS key → NULL; else FALSE.
	if (!mark_expression.empty() && UsesDisjunctiveMembership()) {
		auto or_list = [](const vector<string> &items) {
			string out;
			for (size_t i = 0; i < items.size(); i++) {
				out += (i ? " OR " : "") + items[i];
			}
			return out;
		};
		vector<string> lhs_nulls, rhs_nulls;
		for (const auto &l : mark_membership_lhs) {
			lhs_nulls.push_back("(" + l + ") IS NULL");
		}
		for (const auto &r : mark_membership_rhs) {
			rhs_nulls.push_back("(" + r + ") IS NULL");
		}
		const string matched =
		    "EXISTS (SELECT 1 FROM " + right_cte_name + " WHERE " + or_list(mark_membership_comparisons) + ")";
		const string rhs_has_null = "EXISTS (SELECT 1 FROM " + right_cte_name + " WHERE " + or_list(rhs_nulls) + ")";
		const string mark = "CASE WHEN " + or_list(lhs_nulls) + " THEN NULL WHEN " + matched + " THEN TRUE WHEN " +
		                    rhs_has_null + " THEN NULL ELSE FALSE END";
		vector<string> select_cols(cte_column_list.begin(), cte_column_list.end() - 1);
		select_cols.push_back(mark);
		return "SELECT " + VecToSeparatedList(select_cols) + " FROM " + left_cte_name;
	}
	if (!mark_expression.empty() && !mark_membership_conditions.empty()) {
		// matched: a correlated row satisfies every join condition (all membership comparisons AND any
		// correlation keys).
		const string matched =
		    "EXISTS (SELECT 1 FROM " + right_cte_name + " WHERE " + JoinConditionsToSQL(join_conditions) + ")";
		// indeterminate: no TRUE match, but a *correlated* row exists whose per-row membership predicate is
		// NULL — i.e. every membership comparison is not-definitely-false (holds or has a NULL operand). The
		// null-safe correlation keys still gate which rows count. AND-ing one clause per comparison handles
		// single- and multi-column IN/ANY/ALL alike (matched rows are caught by the TRUE branch first). This
		// unifies the uncorrelated case (no correlation conditions) and the correlated case.
		vector<string> indeterminate_conds = mark_correlation_conditions;
		for (const auto &mc : mark_membership_conditions) {
			indeterminate_conds.push_back(mc);
		}
		const string indeterminate =
		    "EXISTS (SELECT 1 FROM " + right_cte_name + " WHERE " + JoinConditionsToSQL(indeterminate_conds) + ")";
		const string mark = "CASE WHEN " + matched + " THEN TRUE WHEN " + indeterminate + " THEN NULL ELSE FALSE END";
		vector<string> select_cols(cte_column_list.begin(), cte_column_list.end() - 1);
		select_cols.push_back(mark);
		return "SELECT " + VecToSeparatedList(select_cols) + " FROM " + left_cte_name;
	}
	const string hint = SparkBroadcastHint(dialect);
	std::ostringstream join_str;
	vector<string> select_cols = select_expressions.empty() ? cte_column_list : select_expressions;
	// Other MARK joins (EXISTS, correlated/DELIM, multi-condition) render as LEFT JOIN + a 2-valued mark.
	// The mark must express "did the RHS have a matching row?". A key-based `(rhs_key IS NOT NULL)` is WRONG
	// when the correlation key can itself be NULL and legitimately matches (`NULL IS NOT DISTINCT FROM NULL`):
	// the matched rhs_key is NULL, so `IS NOT NULL` reads false even though a row matched. Instead attach a
	// non-null sentinel (`TRUE AS _lpts_matched`) to the deduped RHS and test THAT — it is NULL only when the
	// LEFT JOIN found no partner, regardless of the join key's nullability. (The `true` mark — an EXISTS with
	// no join condition — needs no sentinel.)
	const bool use_match_sentinel = !mark_expression.empty() && mark_expression != "true";
	if (!mark_expression.empty() && !cte_column_list.empty()) {
		select_cols.assign(cte_column_list.begin(), cte_column_list.end() - 1);
		select_cols.push_back(use_match_sentinel ? "(" + right_cte_name + "._lpts_matched IS NOT NULL)"
		                                         : mark_expression);
		join_str << "SELECT " << hint;
		join_str << VecToSeparatedList(select_cols) << " FROM ";
	} else {
		join_str << "SELECT " << hint;
		join_str << VecToSeparatedList(select_cols) << " FROM ";
	}
	// RIGHT_SEMI / RIGHT_ANTI: the preserved (output) side is the RIGHT CTE.
	// Emit as "right SEMI/ANTI JOIN left" so the preserved side is on the left in SQL.
	// cte_column_list already contains only the preserved side's columns (from GetColumnBindings).
	if (join_type == JoinType::RIGHT_SEMI || join_type == JoinType::RIGHT_ANTI) {
		if (is_asof) {
			throw NotImplementedException("LPTS_UNSUPPORTED_JOIN_TYPE: ASOF RIGHT_SEMI/RIGHT_ANTI are not implemented");
		}
		join_str << right_cte_name << " ";
		join_str << (join_type == JoinType::RIGHT_SEMI ? "SEMI" : "ANTI");
		join_str << " JOIN " << left_cte_name;
		join_str << " ON " << JoinConditionsToSQL(join_conditions);
		return join_str.str();
	}

	join_str << left_cte_name;
	join_str << " ";
	if (is_asof) {
		join_str << "ASOF ";
	}
	switch (join_type) {
	case JoinType::INNER:
		if (!is_asof) {
			join_str << EnumUtil::ToString(join_type);
		}
		break;
	case JoinType::LEFT:
	case JoinType::RIGHT:
	case JoinType::OUTER:
	case JoinType::SEMI:
	case JoinType::ANTI:
		join_str << EnumUtil::ToString(join_type);
		break;
	case JoinType::SINGLE:
		// DuckDB uses SINGLE joins for scalar subqueries. They behave like a
		// LEFT join when the RHS has at most one matching row per LHS row.
		join_str << "LEFT";
		break;
	default:
		ThrowLptsNotImplemented("LPTS_UNSUPPORTED_JOIN_TYPE", dialect, "join_type", EnumUtil::ToString(join_type),
		                        "JoinNode", "join type is not implemented by LPTS");
	}
	join_str << " JOIN ";
	// Deduplicate the right side so a left row isn't multiplied by duplicate RHS rows. MARK→LEFT joins need
	// this because IN/EXISTS treat the RHS as a set; SINGLE joins (scalar subqueries) need it because the
	// subquery must yield at most one row per outer row, but a decorrelated non-aggregated subquery can
	// carry duplicate rows per correlation key.
	if (use_match_sentinel) {
		// Non-null match sentinel (see above): NULL after the LEFT JOIN iff no RHS partner.
		join_str << "(SELECT DISTINCT *, TRUE AS _lpts_matched FROM " << right_cte_name << ") AS " << right_cte_name;
	} else if (!mark_expression.empty() || join_type == JoinType::SINGLE) {
		join_str << "(SELECT DISTINCT * FROM " << right_cte_name << ") AS " << right_cte_name;
	} else {
		join_str << right_cte_name;
	}
	join_str << " ON ";
	join_str << JoinConditionsToSQL(join_conditions);
	return join_str.str();
}

bool JoinNode::BuildSelectParts(SqlDialect dialect, SelectParts &out) const {
	(void)dialect;
	// MARK→LEFT, RIGHT_SEMI/ANTI, ASOF and SINGLE joins have bespoke rendering (SINGLE deduplicates its
	// RHS in ToQuery) — keep those.
	if (!mark_expression.empty() || is_asof || join_type == JoinType::RIGHT_SEMI || join_type == JoinType::RIGHT_ANTI ||
	    join_type == JoinType::SINGLE) {
		return false;
	}
	switch (join_type) {
	case JoinType::INNER:
	case JoinType::LEFT:
	case JoinType::RIGHT:
	case JoinType::OUTER:
	case JoinType::SEMI:
	case JoinType::ANTI:
		break;
	default:
		return false;
	}
	out.select_hint = SparkBroadcastHint(dialect);
	out.select_exprs = select_expressions.empty() ? cte_column_list : select_expressions;
	out.from = {left_cte_name, true};
	out.join = SelectJoin {{right_cte_name, true}, join_type, JoinConditionsToSQL(join_conditions)};
	return true;
}

vector<string> PositionalJoinNode::CteReads(SqlDialect dialect) const {
	return {left_cte_name, right_cte_name};
}

string PositionalJoinNode::ToQuery(SqlDialect dialect) {
	RequireDuckDBDialect(dialect, "PositionalJoinNode", "POSITIONAL JOIN");
	std::ostringstream join_str;
	join_str << "SELECT " << VecToSeparatedList(cte_column_list) << " FROM ";
	join_str << left_cte_name << " POSITIONAL JOIN " << right_cte_name;
	return join_str.str();
}

bool SampleNode::BuildSelectParts(SqlDialect dialect, SelectParts &out) const {
	(void)dialect;
	out.select_exprs = cte_column_list;
	out.from.sql = child_cte_name + " USING SAMPLE " + sample_clause;
	out.additional_cte_reads.push_back(child_cte_name);
	return true;
}

string SampleNode::ToQuery(SqlDialect dialect) {
	RequireDuckDBDialect(dialect, "SampleNode", "USING SAMPLE");
	vector<string> items;
	string tail;
	bool distinct;
	SelectListAndTail(dialect, items, tail, distinct);
	return "SELECT " + VecToSeparatedList(items) + tail;
}

SelectParts UnionNode::Branch::BuildSelectParts(idx_t arity) const {
	SelectParts parts;
	// An ORDER BY can leave a hidden sort key on a branch. Project only the union's visible columns.
	if (arity > 0 && columns.size() > arity) {
		parts.select_exprs.assign(columns.begin(), columns.begin() + arity);
	} else {
		parts.select_exprs.emplace_back("*");
	}
	parts.from = {cte_name, true};
	return parts;
}

vector<string> UnionNode::CteReads(SqlDialect dialect) const {
	vector<string> reads;
	reads.reserve(branches.size());
	for (const auto &branch : branches) {
		reads.push_back(branch.cte_name);
	}
	return reads;
}

string UnionNode::ToQuery(SqlDialect dialect) {
	return RenderUnion(*this, 0, [](const SelectParts &parts, idx_t) {
		return "SELECT " + VecToSeparatedList(parts.select_exprs) + " FROM " + parts.from.sql;
	});
}

vector<string> ExceptNode::CteReads(SqlDialect dialect) const {
	return {left_cte_name, right_cte_name};
}

string ExceptNode::ToQuery(SqlDialect dialect) {
	std::ostringstream except_str;
	except_str << "SELECT * FROM ";
	except_str << left_cte_name;
	if (is_except_all) {
		except_str << " EXCEPT ALL ";
	} else {
		except_str << " EXCEPT ";
	}
	except_str << "SELECT * FROM ";
	except_str << right_cte_name;
	return except_str.str();
}

vector<string> CteSetOperationNode::CteReads(SqlDialect dialect) const {
	return {left_cte_name, right_cte_name};
}

string CteSetOperationNode::ToQuery(SqlDialect dialect) {
	vector<string> left_columns = left_select_columns;
	vector<string> right_columns = right_select_columns;
	if (dialect == SqlDialect::DUCKDB) {
		for (idx_t i = 0; i < output_collations.size() && i < left_columns.size() && i < right_columns.size(); i++) {
			if (output_collations[i].empty()) {
				continue;
			}
			const string suffix = ") COLLATE " + QuoteIdentifier(output_collations[i]);
			left_columns[i] = "(" + left_columns[i] + suffix;
			right_columns[i] = "(" + right_columns[i] + suffix;
		}
	}
	std::ostringstream setop_str;
	setop_str << "SELECT " << VecToSeparatedList(left_columns) << " FROM ";
	setop_str << left_cte_name;
	setop_str << " " << op_name;
	if (is_all) {
		setop_str << " ALL";
	}
	setop_str << " SELECT " << VecToSeparatedList(right_columns) << " FROM ";
	setop_str << right_cte_name;
	return setop_str.str();
}

bool OrderNode::BuildSelectParts(SqlDialect dialect, SelectParts &out) const {
	(void)dialect;
	// Use explicit column list so COLUMN_LIFETIME projection_map pruning is
	// respected: SELECT * would expose more columns than the CTE header declares.
	out.select_exprs = cte_column_list;
	out.from = {child_cte_name, true};
	out.order_items = order_items;
	return true;
}

string OrderNode::ToQuery(SqlDialect dialect) {
	vector<string> items;
	string tail;
	bool distinct;
	SelectListAndTail(dialect, items, tail, distinct);
	return "SELECT " + VecToSeparatedList(items) + tail;
}

bool LimitNode::BuildSelectParts(SqlDialect dialect, SelectParts &out) const {
	(void)dialect;
	out.select_exprs = cte_column_list;
	out.from = {child_cte_name, true};
	if (!limit_str.empty()) {
		if (limit_needs_child_scalar) {
			out.additional_cte_reads.push_back(child_cte_name);
		}
		out.limit =
		    limit_needs_child_scalar ? ("(SELECT first(" + limit_str + ") FROM " + child_cte_name + ")") : limit_str;
		if (is_percentage) {
			out.limit += " %";
		}
	}
	if (!offset_str.empty()) {
		if (offset_needs_child_scalar) {
			out.additional_cte_reads.push_back(child_cte_name);
		}
		out.offset =
		    offset_needs_child_scalar ? ("(SELECT first(" + offset_str + ") FROM " + child_cte_name + ")") : offset_str;
	}
	return true;
}

string LimitNode::ToQuery(SqlDialect dialect) {
	vector<string> items;
	string tail;
	bool distinct;
	SelectListAndTail(dialect, items, tail, distinct);
	return "SELECT " + VecToSeparatedList(items) + tail;
}

bool TopNNode::BuildSelectParts(SqlDialect dialect, SelectParts &out) const {
	(void)dialect;
	out.select_exprs = cte_column_list;
	out.from = {child_cte_name, true};
	out.order_items = order_items;
	if (limit > 0) {
		out.limit = std::to_string(limit);
	}
	if (offset > 0) {
		out.offset = std::to_string(offset);
	}
	return true;
}

string TopNNode::ToQuery(SqlDialect dialect) {
	vector<string> items;
	string tail;
	bool distinct;
	SelectListAndTail(dialect, items, tail, distinct);
	return "SELECT " + VecToSeparatedList(items) + tail;
}

bool DistinctNode::BuildSelectParts(SqlDialect dialect, SelectParts &out) const {
	(void)dialect;
	// DISTINCT ON renders as a row_number() subquery + filter (see ToQuery), which is not a plain SELECT
	// block, so it cannot be fused into a parent SELECT.
	if (is_distinct_on) {
		return false;
	}
	out.distinct = true;
	out.select_exprs = cte_column_list;
	out.from = {child_cte_name, true};
	return true;
}

vector<string> DistinctNode::CteReads(SqlDialect dialect) const {
	return {child_cte_name};
}

string DistinctNode::ToQuery(SqlDialect dialect) {
	if (is_distinct_on && !distinct_on_targets.empty()) {
		return BuildDistinctOnQuery(cte_column_list, distinct_on_targets, distinct_on_orders, child_cte_name);
	}
	vector<string> items;
	string tail;
	bool distinct;
	SelectListAndTail(dialect, items, tail, distinct);
	return "SELECT DISTINCT " + VecToSeparatedList(items) + tail;
}

vector<string> DelimGetNode::CteReads(SqlDialect dialect) const {
	return {source_cte_name};
}

string DelimGetNode::ToQuery(SqlDialect dialect) {
	std::ostringstream s;
	s << "SELECT DISTINCT ";
	if (source_cols.empty()) {
		s << "*";
	} else {
		s << VecToSeparatedList(source_cols);
	}
	s << " FROM " << source_cte_name;
	return s.str();
}

bool MergedSelectNode::BuildSelectParts(SqlDialect dialect, SelectParts &out) const {
	(void)dialect;
	out.select_exprs = select_exprs; // raw expressions; the output names live in cte_column_list
	out.from = from;
	out.where_conds = where_conditions;
	out.having_conds = having_conditions;
	out.group_by = group_by_text;
	out.order_items = order_items;
	out.limit = limit_str;
	out.offset = offset_str;
	return true;
}

string MergedSelectNode::ToQuery(SqlDialect dialect) {
	vector<string> items;
	string tail;
	bool distinct;
	SelectListAndTail(dialect, items, tail, distinct);
	vector<string> aliased;
	aliased.reserve(items.size());
	for (size_t i = 0; i < items.size(); i++) {
		aliased.push_back(items[i] + " AS " + cte_column_list[i]);
	}
	return "SELECT " + VecToSeparatedList(aliased) + tail;
}

vector<string> RecursiveCteNode::CteReads(SqlDialect dialect) const {
	auto reads = recursive_reads;
	reads.push_back(anchor_cte_name);
	return reads;
}

string RecursiveCteNode::ToQuery(SqlDialect dialect) {
	string union_kw = union_all ? "\nUNION ALL\n" : "\nUNION\n";
	return "SELECT " + VecToSeparatedList(anchor_cols) + " FROM " + anchor_cte_name + union_kw + "(" +
	       recursive_step_sql + ")";
}

/// Serialize the entire CTE list into a SQL string.
/// Output format: WITH cte_0(...) AS (...), cte_1(...) AS (...), ... SELECT ...;
string CteList::ToQuery(const bool use_newlines, const vector<string> &output_names, CteLayout layout) {
	// Override final column aliases if output_names are provided
	if (!output_names.empty()) {
		auto *fr = dynamic_cast<FinalReadNode *>(final_node.get());
		if (fr) {
			for (size_t i = 0; i < output_names.size() && i < fr->final_column_list.size(); i++) {
				if (!output_names[i].empty()) {
					fr->final_column_list[i] = output_names[i];
				}
			}
		}
	}

	(void)use_newlines; // output is always pretty-printed.

	// DuckDB's common-subplan optimizer cannot currently compare some attached-catalog scan bind data. Finish the
	// serialization-size compaction here, where generated CTE and column identities can be normalized positionally.
	// This is deliberately gated by DuckDB's logical-plan repeatability classification: sharing must never change how
	// often volatile expressions, sampling, unknown table functions, recursive plans, or writes are evaluated.
	vector<PreparedCte> prepared;
	prepared.reserve(nodes.size());
	unordered_map<string, idx_t> signature_to_prepared;
	unordered_map<string, string> canonical_replacements;
	unordered_set<string> reused_ctes;
	const bool deduplicate = dialect == SqlDialect::DUCKDB && plan_is_repeatable && !has_recursive_cte;
	for (auto &node : nodes) {
		SelectParts parts;
		const bool has_select_parts = node->BuildSelectParts(dialect, parts);
		string body;
		if (!has_select_parts) {
			body = node->ToQuery(dialect);
		}

		const bool eligible = deduplicate && !node->materialized;
		if (eligible) {
			string signature;
			if (has_select_parts) {
				SelectParts canonical_parts = parts;
				RenameParts(canonical_parts, canonical_replacements, dialect);
				signature = BuildReuseSignature(*node, std::move(canonical_parts), dialect);
			} else {
				// Constant scans and other nodes with bespoke SQL still have repeatable bodies.
				signature = BuildReuseSignature(*node, body);
			}
			auto match = signature_to_prepared.find(signature);
			if (match != signature_to_prepared.end()) {
				auto &representative = *prepared[match->second].node;
				D_ASSERT(representative.cte_column_list.size() == node->cte_column_list.size());
				canonical_replacements[node->cte_name] = representative.cte_name;
				for (idx_t i = 0; i < node->cte_column_list.size(); i++) {
					if (node->cte_column_list[i] != representative.cte_column_list[i]) {
						canonical_replacements[node->cte_column_list[i]] = representative.cte_column_list[i];
					}
				}
				reused_ctes.insert(representative.cte_name);
				LPTS_DEBUG_PRINT("[LPTS-CTE] Reusing common subplan '" + representative.cte_name + "' for '" +
				                 node->cte_name + "'");

				// Keep the consumer-visible relation and column identities distinct. A positional alias CTE avoids
				// turning a parent join into an ambiguous self-join while still sharing the expensive producer.
				SelectParts alias_parts;
				alias_parts.select_exprs = representative.cte_column_list;
				alias_parts.from = {representative.cte_name, true};
				PreparedCte alias {
				    node.get(), true, false, std::move(alias_parts), string(), {{representative.cte_name, true}}};
				prepared.push_back(std::move(alias));
				continue;
			}
			signature_to_prepared.emplace(signature, prepared.size());
		}

		PreparedCte entry {node.get(), has_select_parts, node->materialized, std::move(parts), std::move(body), {}};
		entry.reads = CollectCteReads(entry, dialect);
		prepared.push_back(std::move(entry));

		// A retained CTE gives these names a new positional definition. References after this boundary belong to that
		// output, not to an earlier duplicate producer that happened to use the same generated column identity.
		for (const auto &column : node->cte_column_list) {
			canonical_replacements.erase(column);
		}
	}

	auto *fr = dynamic_cast<FinalReadNode *>(final_node.get());
	string final_child_name;
	vector<string> final_child_columns;
	string final_reference_sql;
	if (fr) {
		final_child_name = fr->ChildCteName();
		final_child_columns = fr->ChildCteColumnList();
	} else {
		if (auto *insert = dynamic_cast<const InsertNode *>(final_node.get())) {
			final_child_name = insert->ChildCteName();
		}
		final_reference_sql = final_node->ToQuery(dialect);
	}

	if (!reused_ctes.empty()) {
		// A larger reused parent can make alias CTEs from an earlier, smaller match unreachable. Keep only nodes
		// reachable from the final statement so nested matches do not leave dead SQL or redundant materialization
		// boundaries.
		unordered_set<string> required {final_child_name};
		vector<bool> live(prepared.size(), false);
		for (idx_t i = prepared.size(); i-- > 0;) {
			if (required.find(prepared[i].node->cte_name) == required.end()) {
				continue;
			}
			live[i] = true;
			for (const auto &read : prepared[i].reads) {
				required.insert(read.name);
			}
		}
		vector<PreparedCte> reachable;
		reachable.reserve(prepared.size());
		for (idx_t i = 0; i < prepared.size(); i++) {
			if (live[i]) {
				reachable.push_back(std::move(prepared[i]));
			}
		}
		prepared = std::move(reachable);
	}
	// Count references after pruning so a reused producer is materialized only
	// when it remains shared, and a depth boundary is added only to a single-use
	// node whose evaluation count cannot change. Short plans cannot reach the
	// depth limit and need no extra SQL scan.
	const bool check_inline_depth =
	    dialect == SqlDialect::DUCKDB && !has_recursive_cte && prepared.size() >= MAX_INLINE_CTE_DEPTH;
	const bool scope_queries = layout == CteLayout::SCOPED && dialect == SqlDialect::DUCKDB && !has_recursive_cte &&
	                           std::any_of(prepared.begin(), prepared.end(), OpensQueryScope);
	unordered_map<string, idx_t> reference_counts;
	if (!reused_ctes.empty() || check_inline_depth || scope_queries) {
		reference_counts[final_child_name]++;
		for (const auto &consumer : prepared) {
			for (const auto &read : consumer.reads) {
				reference_counts[read.name]++;
			}
		}
		for (auto &entry : prepared) {
			if (reused_ctes.find(entry.node->cte_name) != reused_ctes.end()) {
				entry.materialized = reference_counts[entry.node->cte_name] > 1;
			}
		}
	}

	// DuckDB can inline singly referenced CTEs during planning. A long chain can
	// therefore become one deeply nested plan, overflowing the small stack of a
	// query worker while decorrelating subqueries. Keep the inlined depth bounded
	// with a few real CTE boundaries. Each generated CTE represents a logical
	// operator, so materializing a single-use node preserves its bag result.
	if (check_inline_depth) {
		unordered_map<string, idx_t> inline_depth;
		for (auto &entry : prepared) {
			idx_t depth = 1;
			for (const auto &read : entry.reads) {
				auto predecessor = inline_depth.find(read.name);
				if (predecessor != inline_depth.end()) {
					depth = std::max(depth, predecessor->second + 1);
				}
			}
			if (depth >= MAX_INLINE_CTE_DEPTH && reference_counts[entry.node->cte_name] == 1) {
				entry.materialized = true;
			}
			inline_depth[entry.node->cte_name] = entry.materialized ? 0 : depth;
		}
	}

	unordered_set<string> derived_table_ctes;
	if (!scope_queries && !has_recursive_cte && dialect == SqlDialect::DUCKDB) {
		derived_table_ctes = CompactFlatWithList(prepared, final_child_name, reference_counts);
	}
	QueryScopes scopes(prepared, final_child_name, reference_counts, scope_queries, plan_is_repeatable,
	                   derived_table_ctes);
	LPTS_DEBUG_PRINT("[LPTS-CTE] " + std::to_string(scopes.Definitions(0).size()) + " top-level CTEs after placement");

	// Inline the last CTE as the final SELECT when possible: instead of emitting it as a CTE and
	// then a redundant closing "SELECT ... FROM <last_cte>", turn its body into the result (with its
	// output columns aliased to the user-facing names). Only when the final node is a FinalReadNode
	// whose child is the last CTE and that CTE renders as a plain SELECT (BuildSelectParts succeeds).
	SelectParts last_parts;
	const bool inline_last = fr && !prepared.empty() && !prepared.back().materialized &&
	                         prepared.back().node->cte_name == final_child_name && prepared.back().has_select_parts &&
	                         (!scope_queries || scopes.Definitions(QueryScopes::Body(prepared.size() - 1)).empty());
	if (inline_last) {
		scopes.InlineFinal();
		last_parts = prepared.back().select_parts;
		if (last_parts.select_exprs.size() > fr->final_column_list.size()) {
			last_parts.select_exprs.resize(fr->final_column_list.size());
		}
	}
	const bool check_depth = layout == CteLayout::SCOPED && dialect == SqlDialect::DUCKDB;
	const bool wrap_recursive_result = has_recursive_cte && dialect == SqlDialect::DUCKDB && fr;
	if (check_depth) {
		scopes.CheckDepth(prepared, wrap_recursive_result);
	}
	const size_t emit_count = inline_last ? prepared.size() - 1 : prepared.size();

	// Build a "de-prefix" rename map for column identifiers: a generated t{N}_{bare} column name
	// collapses to its bare {bare} form when that bare is globally unique across all introduced
	// column names and is a safe unquoted identifier. Relation names stay intact, including those
	// rendered as derived-table aliases. The final inlined SELECT defines only its user-facing names.
	unordered_set<string> cte_names;
	for (size_t i = 0; i < emit_count; i++) {
		cte_names.insert(prepared[i].node->cte_name);
	}
	// Uniqueness is judged CASE-INSENSITIVELY: DuckDB resolves identifiers ignoring case, so de-prefixing
	// both t0_hello and t1_HeLlO (distinct as strings) would make every later `hello` reference ambiguous.
	unordered_map<string, int> bare_count;
	unordered_set<string> seen_full;
	for (size_t i = 0; i < emit_count; i++) {
		for (const auto &col : prepared[i].node->cte_column_list) {
			if (seen_full.insert(col).second) {
				bare_count[StringUtil::Lower(StripGeneratedTablePrefix(col))]++;
			}
		}
	}
	unordered_map<string, string> rename;
	for (const auto &full : seen_full) {
		if (!HasGeneratedTablePrefix(full) || cte_names.count(full)) {
			continue;
		}
		const string bare = StripGeneratedTablePrefix(full);
		// Unsafe to expose bare: a reserved keyword / non-identifier (QuoteIdentifier would quote it)
		// or a name that itself looks like a generated prefix. Keep those prefixed.
		if (bare_count[StringUtil::Lower(bare)] == 1 && QuoteIdentifier(bare) == bare &&
		    !HasGeneratedTablePrefix(bare)) {
			rename[full] = bare;
		}
	}

	std::ostringstream out;
	QueryRenderer renderer(prepared, scopes, rename, dialect);
	renderer.Definitions(out, 0, 0, has_recursive_cte);

	// Final statement at column 0.
	if (inline_last) {
		out << renderer.FinalSelect(std::move(last_parts), fr->final_column_list);
	} else if (fr) {
		// Closing "SELECT <child col> AS <user name> FROM <last cte>".
		SelectParts p;
		for (const auto &c : final_child_columns) {
			p.select_exprs.push_back(SubstituteColumnTokens(c, rename, dialect));
		}
		p.from = {final_child_name, true};
		out << RenderSelectPretty(p, fr->final_column_list, 0, dialect);
	} else {
		// Non-SELECT terminal (e.g. INSERT): keep its own rendering, but put the trailing
		// "SELECT * FROM <cte>" source on its own line so it reads consistently below the CTEs.
		string stmt = SubstituteColumnTokens(final_reference_sql, rename, dialect);
		const auto src = stmt.find(" SELECT * FROM ");
		if (src != string::npos) {
			stmt.replace(src, 1, "\n");
		}
		out << stmt;
	}
	out << ";";

	// Drop any "x AS x" that the de-prefixing (or pass-through naming) produced.
	string sql = SwallowSelfAlias(out.str(), dialect);
	if (wrap_recursive_result) {
		// A materialization boundary around the result keeps DuckDB 2.0's recursive
		// pipeline state intact without eagerly evaluating an unneeded recursive branch.
		sql.pop_back(); // terminal semicolon
		sql = "WITH __lpts_result AS MATERIALIZED (\n" + sql + "\n) SELECT * FROM __lpts_result;";
	}
	if (check_depth) {
		CheckLptsSqlNesting(sql);
		if (has_recursive_cte) {
			auto parser = Parser::GetBuiltinParser();
			parser.ParseQuery(sql);
			CheckLptsParsedQueryDepth(*parser.statements[0], /*check_cte_depth=*/true);
		}
	}
	return sql;
}

} // namespace duckdb
