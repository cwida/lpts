//==============================================================================
// cte_nodes.cpp
//
// CTE node class implementations: ToQuery() for each node type, and CteList
// serialization to a SQL string.
//==============================================================================

#include "cte_nodes.hpp"
#include "lpts_helpers.hpp"
#include "lpts_debug.hpp"
#include "duckdb/parser/statement/insert_statement.hpp"
#include "duckdb/parser/keyword_helper.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/planner/operator/logical_set_operation.hpp"
#include "duckdb/planner/expression/bound_lambda_expression.hpp"
#include "duckdb/planner/expression/bound_lambdaref_expression.hpp"
#include "duckdb/planner/expression/bound_operator_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/function/lambda_functions.hpp"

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

/// Single-line tail (" FROM ... [WHERE ...] [GROUP BY ...] [HAVING ...] [ORDER BY ...] [LIMIT/OFFSET]").
string RenderTail(const SelectParts &p, SqlDialect dialect) {
	std::ostringstream t;
	t << " FROM " << p.from;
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
string RenderSelectPretty(const SelectParts &p, const vector<string> &out_names, size_t pos, SqlDialect dialect) {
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
	EmitClauseValue(s, pos, expr_col, "FROM", p.from);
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

/// Pretty-print a CTE header: "<name> (<wrapped column list>) AS [MATERIALIZED] (".
string RenderCteHeader(const string &name, const vector<string> &cols, bool materialized, SqlDialect dialect) {
	std::ostringstream s;
	s << name;
	if (!cols.empty()) {
		// Quote where needed: generated t{N}_ names pass through unchanged, but a recursive CTE header
		// carries user-facing (stripped) names that can be reserved words ("begin", "end").
		vector<string> quoted;
		quoted.reserve(cols.size());
		for (const auto &c : cols) {
			quoted.push_back(QuoteIdentifier(c));
		}
		s << " (";
		size_t col = name.size() + 2; // after "<name> ("
		AppendWrapped(s, col, quoted, ", ", name.size() + 2);
		s << ")";
	}
	s << (materialized && SupportsMaterializedCte(dialect) ? " AS MATERIALIZED (" : " AS (");
	return s.str();
}

/// Apply a column-token rename map to every string in a SelectParts (in place).
void RenameParts(SelectParts &p, const unordered_map<string, string> &m, SqlDialect dialect) {
	if (m.empty()) {
		return;
	}
	for (auto &e : p.select_exprs) {
		e = SubstituteColumnTokens(e, m, dialect);
	}
	p.select_hint = SubstituteColumnTokens(p.select_hint, m, dialect);
	p.from = SubstituteColumnTokens(p.from, m, dialect);
	for (auto &c : p.where_conds) {
		c = SubstituteColumnTokens(c, m, dialect);
	}
	p.group_by = SubstituteColumnTokens(p.group_by, m, dialect);
	for (auto &c : p.having_conds) {
		c = SubstituteColumnTokens(c, m, dialect);
	}
	for (auto &o : p.order_items) {
		o = SubstituteColumnTokens(o, m, dialect);
	}
	p.limit = SubstituteColumnTokens(p.limit, m, dialect);
	p.offset = SubstituteColumnTokens(p.offset, m, dialect);
}

struct PreparedCte {
	CteNode *node;
	bool has_select_parts;
	bool materialized;
	SelectParts select_parts;
	string body;
	vector<string> dependencies;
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

template <class CALLBACK>
void VisitIdentifierTokenPositions(const string &sql, SqlDialect dialect, CALLBACK &&callback) {
	for (idx_t i = 0; i < sql.size();) {
		const auto quoted_end = DialectSkipQuotedToken(sql, i, dialect);
		if (quoted_end != i) {
			i = quoted_end;
			continue;
		}
		const auto c = static_cast<unsigned char>(sql[i]);
		if (!std::isalpha(c) && sql[i] != '_') {
			i++;
			continue;
		}
		const idx_t start = i++;
		while (i < sql.size()) {
			const auto next = static_cast<unsigned char>(sql[i]);
			if (!std::isalnum(next) && sql[i] != '_') {
				break;
			}
			i++;
		}
		callback(sql.substr(start, i - start), start, i);
	}
}

template <class CALLBACK>
void VisitIdentifierTokens(const string &sql, SqlDialect dialect, CALLBACK &&callback) {
	VisitIdentifierTokenPositions(sql, dialect, [&](const string &token, idx_t, idx_t) { callback(token); });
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

void CountRelationReferences(const string &sql, SqlDialect dialect, bool starts_from_clause,
                             const unordered_set<string> &cte_names,
                             unordered_map<string, CteReferenceCounts> &counts) {
	VisitIdentifierTokenPositions(sql, dialect, [&](const string &token, idx_t start, idx_t end) {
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
string SubstituteDerivedTables(const string &sql, SqlDialect dialect, bool starts_from_clause,
                               const unordered_map<string, string> &derived_tables) {
	string result;
	idx_t copied = 0;
	VisitIdentifierTokenPositions(sql, dialect, [&](const string &token, idx_t start, idx_t end) {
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

/// Visit every SQL fragment of a SelectParts; only FROM starts with a relation.
template <class CALLBACK>
void ForEachPartsFragment(SelectParts &p, CALLBACK &&callback) {
	for (auto &e : p.select_exprs) {
		callback(e, false);
	}
	callback(p.from, true);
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

vector<string> CollectCteDependencies(const string &sql, SqlDialect dialect, const unordered_set<string> &cte_names) {
	vector<string> result;
	unordered_set<string> seen;
	VisitIdentifierTokens(sql, dialect, [&](const string &token) {
		if (cte_names.find(token) != cte_names.end() && seen.insert(token).second) {
			result.push_back(token);
		}
	});
	return result;
}

void CountCteReferences(const string &sql, SqlDialect dialect, const unordered_set<string> &cte_names,
                        unordered_map<string, idx_t> &references) {
	VisitIdentifierTokens(sql, dialect, [&](const string &token) {
		if (cte_names.find(token) != cte_names.end()) {
			references[token]++;
		}
	});
}

string PreparedCteBody(const PreparedCte &entry, SqlDialect dialect) {
	return entry.has_select_parts ? RenderSelectPretty(entry.select_parts, {}, 0, dialect) : entry.body;
}

} // namespace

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
	out.from = catalog.empty() ? (snapshot ? DialectQuoteIdent(table_name, dialect) : table_name)
	                           : DialectQualifiedTableName(catalog, schema_path, table_name, dialect);
	out.from += RenderSnapshotSuffix(snapshot.get(), dialect);
	out.where_conds = table_filters; // already complete conditions; the renderer wraps each in parens
	return true;
}

bool FilterNode::BuildSelectParts(SqlDialect dialect, SelectParts &out) const {
	(void)dialect;
	// Use explicit column list so COLUMN_LIFETIME projection_map pruning is
	// respected: SELECT * would expose more columns than the CTE header declares.
	out.select_exprs = cte_column_list;
	out.from = child_cte_name;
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
	out.from = child_cte_name;
	return true;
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
	out.from = child_cte_name;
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
	if (dialect == SqlDialect::DUCKDB && !mark_expression.empty() && native_mark_syntax_supported) {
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
	if (!mark_expression.empty() && mark_membership_comparisons.size() > 1 && !mark_join_has_equality) {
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
	std::ostringstream f;
	f << left_cte_name << " ";
	switch (join_type) {
	case JoinType::INNER:
	case JoinType::LEFT:
	case JoinType::RIGHT:
	case JoinType::OUTER:
	case JoinType::SEMI:
	case JoinType::ANTI:
		f << EnumUtil::ToString(join_type);
		break;
	case JoinType::SINGLE:
		f << "LEFT";
		break;
	default:
		return false;
	}
	f << " JOIN " << right_cte_name << " ON " << JoinConditionsToSQL(join_conditions);
	out.select_hint = SparkBroadcastHint(dialect);
	out.select_exprs = select_expressions.empty() ? cte_column_list : select_expressions;
	out.from = f.str();
	return true;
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
	out.from = child_cte_name + " USING SAMPLE " + sample_clause;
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

string UnionNode::ToQuery(SqlDialect dialect) {
	// A branch that exposes MORE columns than the union's arity (e.g. an inner ORDER BY key kept as an
	// extra projected column) must select only the first arity-many columns — `SELECT *` would make the
	// two sides' column counts differ.
	const size_t arity = cte_column_list.size();
	std::ostringstream union_str;
	for (size_t i = 0; i < branches.size(); i++) {
		if (i > 0) {
			union_str << (is_union_all ? " UNION ALL " : " UNION ");
		}
		const auto &branch = branches[i];
		if (arity > 0 && branch.columns.size() > arity) {
			vector<string> first_cols(branch.columns.begin(), branch.columns.begin() + arity);
			union_str << "SELECT " << VecToSeparatedList(first_cols) << " FROM ";
		} else {
			union_str << "SELECT * FROM ";
		}
		union_str << branch.cte_name;
	}
	return union_str.str();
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
	out.from = child_cte_name;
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
	out.from = child_cte_name;
	if (!limit_str.empty()) {
		out.limit =
		    limit_needs_child_scalar ? ("(SELECT first(" + limit_str + ") FROM " + child_cte_name + ")") : limit_str;
		if (is_percentage) {
			out.limit += " %";
		}
	}
	if (!offset_str.empty()) {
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
	out.from = child_cte_name;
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
	out.from = child_cte_name;
	return true;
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
	out.from = from_clause;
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

string RecursiveCteNode::ToQuery(SqlDialect dialect) {
	string union_kw = union_all ? "\nUNION ALL\n" : "\nUNION\n";
	return "SELECT " + VecToSeparatedList(anchor_cols) + " FROM " + anchor_cte_name + union_kw + "(" +
	       recursive_step_sql + ")";
}

/// Serialize the entire CTE list into a SQL string.
/// Output format: WITH cte_0(...) AS (...), cte_1(...) AS (...), ... SELECT ...;
string CteList::ToQuery(const bool use_newlines, const vector<string> &output_names) {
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
	unordered_set<string> known_cte_names;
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
				alias_parts.from = representative.cte_name;
				PreparedCte alias {
				    node.get(), true, false, std::move(alias_parts), string(), {representative.cte_name}};
				prepared.push_back(std::move(alias));
				known_cte_names.insert(node->cte_name);
				continue;
			}
			signature_to_prepared.emplace(signature, prepared.size());
		}

		PreparedCte entry {node.get(), has_select_parts, node->materialized, std::move(parts), std::move(body), {}};
		entry.dependencies = CollectCteDependencies(PreparedCteBody(entry, dialect), dialect, known_cte_names);
		prepared.push_back(std::move(entry));
		known_cte_names.insert(node->cte_name);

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
		final_child_columns.reserve(fr->ChildCteColumnList().size());
		SelectParts final_parts;
		for (const auto &column : fr->ChildCteColumnList()) {
			final_child_columns.push_back(column);
			final_parts.select_exprs.push_back(column);
		}
		final_parts.from = final_child_name;
		final_reference_sql = RenderSelectPretty(final_parts, fr->final_column_list, 0, dialect);
	} else {
		final_reference_sql = final_node->ToQuery(dialect);
	}

	if (!reused_ctes.empty()) {
		// A larger reused parent can make alias CTEs from an earlier, smaller match unreachable. Keep only nodes
		// reachable from the final statement so nested matches do not leave dead SQL or redundant materialization
		// boundaries.
		const auto final_dependencies = CollectCteDependencies(final_reference_sql, dialect, known_cte_names);
		unordered_set<string> required(final_dependencies.begin(), final_dependencies.end());
		vector<bool> live(prepared.size(), false);
		for (idx_t i = prepared.size(); i-- > 0;) {
			if (required.find(prepared[i].node->cte_name) == required.end()) {
				continue;
			}
			live[i] = true;
			for (const auto &dependency : prepared[i].dependencies) {
				required.insert(dependency);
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
	constexpr idx_t MAX_INLINE_CTE_DEPTH = 16;
	const bool check_inline_depth =
	    dialect == SqlDialect::DUCKDB && !has_recursive_cte && prepared.size() >= MAX_INLINE_CTE_DEPTH;
	unordered_map<string, idx_t> reference_counts;
	if (!reused_ctes.empty() || check_inline_depth) {
		CountCteReferences(final_reference_sql, dialect, known_cte_names, reference_counts);
		for (const auto &consumer : prepared) {
			CountCteReferences(PreparedCteBody(consumer, dialect), dialect, known_cte_names, reference_counts);
		}
		for (auto &entry : prepared) {
			if (reused_ctes.find(entry.node->cte_name) != reused_ctes.end()) {
				entry.materialized = reference_counts[entry.node->cte_name] > 1;
			}
		}
	}

	// DuckDB inlines singly referenced CTEs during binding. A long chain can
	// therefore become one deeply nested plan, overflowing the small stack of a
	// query worker while decorrelating subqueries. Keep the inlined depth bounded
	// with a few real CTE boundaries. Each generated CTE represents a logical
	// operator, so materializing a single-use node preserves its bag result.
	if (check_inline_depth) {
		unordered_map<string, idx_t> inline_depth;
		for (auto &entry : prepared) {
			idx_t depth = 1;
			for (const auto &dependency : entry.dependencies) {
				auto predecessor = inline_depth.find(dependency);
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

	// DuckDB binds every CTE of one WITH list as another nested plan node, so a few hundred CTEs exhaust a 1 MB
	// stack in the planner even when each CTE depends on only a handful of others. A long list therefore renders
	// each CTE read once as a derived table at that read, which nests only as deep as its real dependencies (the
	// depth boundaries above stay CTEs). DuckDB inlines a CTE read once in the same way, so the plan is unchanged.
	constexpr idx_t MAX_WITH_LIST_CTES = 64;
	unordered_set<string> derived_table_ctes;
	if (dialect == SqlDialect::DUCKDB && !has_recursive_cte && prepared.size() > MAX_WITH_LIST_CTES) {
		unordered_map<string, CteReferenceCounts> counts;
		CountRelationReferences(final_reference_sql, dialect, false, known_cte_names, counts);
		unordered_set<string> read_by_final;
		for (const auto &entry : counts) {
			read_by_final.insert(entry.first);
		}
		for (auto &consumer : prepared) {
			if (consumer.has_select_parts) {
				ForEachPartsFragment(consumer.select_parts, [&](string &fragment, bool starts_from_clause) {
					CountRelationReferences(fragment, dialect, starts_from_clause, known_cte_names, counts);
				});
			} else {
				CountRelationReferences(consumer.body, dialect, false, known_cte_names, counts);
			}
		}
		unordered_map<string, string> derived_tables;
		for (auto &entry : prepared) {
			// Dependencies come first in the list, so every derived table read here is already complete.
			if (!derived_tables.empty()) {
				if (entry.has_select_parts) {
					ForEachPartsFragment(entry.select_parts, [&](string &fragment, bool starts_from_clause) {
						fragment = SubstituteDerivedTables(fragment, dialect, starts_from_clause, derived_tables);
					});
				} else {
					entry.body = SubstituteDerivedTables(entry.body, dialect, false, derived_tables);
				}
			}
			const auto &name = entry.node->cte_name;
			auto count = counts.find(name);
			if (entry.materialized || read_by_final.count(name) || count == counts.end() ||
			    count->second.relation != 1 || count->second.other != 0) {
				continue;
			}
			vector<string> cols;
			for (const auto &c : entry.node->cte_column_list) {
				cols.push_back(QuoteIdentifier(c));
			}
			string derived = "(" + PreparedCteBody(entry, dialect) + ") AS " + name;
			if (!cols.empty()) {
				derived += " (" + VecToSeparatedList(cols) + ")";
			}
			derived_tables.emplace(name, std::move(derived));
			derived_table_ctes.insert(name);
		}
		LPTS_DEBUG_PRINT("[LPTS-CTE] Rendered " + std::to_string(derived_table_ctes.size()) + " of " +
		                 std::to_string(prepared.size()) + " CTEs as derived tables");
	}

	// Inline the last CTE as the final SELECT when possible: instead of emitting it as a CTE and
	// then a redundant closing "SELECT ... FROM <last_cte>", turn its body into the result (with its
	// output columns aliased to the user-facing names). Only when the final node is a FinalReadNode
	// whose child is the last CTE and that CTE renders as a plain SELECT (BuildSelectParts succeeds).
	SelectParts last_parts;
	const bool inline_last = fr && !prepared.empty() && !prepared.back().materialized &&
	                         prepared.back().node->cte_name == final_child_name && prepared.back().has_select_parts;
	if (inline_last) {
		last_parts = prepared.back().select_parts;
		if (last_parts.select_exprs.size() > fr->final_column_list.size()) {
			last_parts.select_exprs.resize(fr->final_column_list.size());
		}
	}
	const size_t emit_count = inline_last ? prepared.size() - 1 : prepared.size();

	// Build a "de-prefix" rename map for column identifiers: a generated t{N}_{bare} column name
	// collapses to its bare {bare} form when that bare is globally unique across all introduced
	// column names and is a safe unquoted identifier. This drops the t{N}_ prefix wherever it isn't
	// needed to disambiguate. CTE names are NOT collapsed; a column whose full name happens to equal
	// a CTE name is left alone so the shared token isn't rewritten. Only the emitted CTEs count
	// (an inlined last CTE contributes no column definitions of its own).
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
	// WITH on its own line, then each CTE definition at column 0 (body indented INDENT_WIDTH).
	vector<size_t> with_entries;
	for (size_t i = 0; i < emit_count; ++i) {
		if (!derived_table_ctes.count(prepared[i].node->cte_name)) {
			with_entries.push_back(i);
		}
	}
	if (!with_entries.empty()) {
		out << (has_recursive_cte ? "WITH RECURSIVE" : "WITH") << "\n";
		for (size_t w = 0; w < with_entries.size(); ++w) {
			auto &entry = prepared[with_entries[w]];
			vector<string> cols;
			cols.reserve(entry.node->cte_column_list.size());
			for (const auto &c : entry.node->cte_column_list) {
				cols.push_back(SubstituteColumnTokens(c, rename, dialect));
			}
			out << RenderCteHeader(entry.node->cte_name, cols, entry.materialized, dialect) << "\n";
			if (entry.has_select_parts) {
				SelectParts p = entry.select_parts;
				RenameParts(p, rename, dialect);
				// DataFusion validates a projection's expression names before applying the
				// enclosing CTE's positional column aliases. Name Feldera projection
				// expressions inside the SELECT so duplicate inputs remain distinguishable.
				const bool name_projection_outputs =
				    dialect == SqlDialect::FELDERA && dynamic_cast<ProjectNode *>(entry.node) != nullptr;
				out << RenderSelectPretty(p, name_projection_outputs ? cols : vector<string>(), INDENT_WIDTH, dialect);
			} else {
				// Fallback (set ops, recursive CTE, table functions): the node's single-line body.
				out << string(INDENT_WIDTH, ' ') << SubstituteColumnTokens(entry.body, rename, dialect);
			}
			out << "\n)" << (w + 1 < with_entries.size() ? ",\n" : "\n");
		}
	}

	// Final statement at column 0.
	if (inline_last) {
		RenameParts(last_parts, rename, dialect);
		out << RenderSelectPretty(last_parts, fr->final_column_list, 0, dialect);
	} else if (fr) {
		// Closing "SELECT <child col> AS <user name> FROM <last cte>".
		SelectParts p;
		for (const auto &c : final_child_columns) {
			p.select_exprs.push_back(SubstituteColumnTokens(c, rename, dialect));
		}
		p.from = final_child_name;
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
	if (has_recursive_cte && dialect == SqlDialect::DUCKDB && fr) {
		// A materialization boundary around the result keeps DuckDB 2.0's recursive
		// pipeline state intact without eagerly evaluating an unneeded recursive branch.
		sql.pop_back(); // terminal semicolon
		return "WITH __lpts_result AS MATERIALIZED (\n" + sql + "\n) SELECT * FROM __lpts_result;";
	}
	return sql;
}

} // namespace duckdb
