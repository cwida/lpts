#include "lpts_helpers.hpp"
#include "lpts_ast.hpp"
#include "duckdb/common/types/variant_iterator.hpp"
#include "duckdb/common/vector/array_vector.hpp"
#include "duckdb/common/vector/list_vector.hpp"
#include "duckdb/common/vector/struct_vector.hpp"
#include "duckdb/function/scalar/variant_utils.hpp"
#include "duckdb/parser/expression/cast_expression.hpp"
#include "duckdb/parser/tableref/at_clause.hpp"
#include "duckdb/planner/logical_operator.hpp"
#include "lpts_sql_scanner.hpp"

#include "duckdb/common/sql_identifier.hpp"

#include <algorithm>
#include <cctype>
#include <regex>

namespace duckdb {

string VecToSeparatedList(const vector<string> &input_list, const string &separator) {
	std::ostringstream ret_str;
	for (size_t i = 0; i < input_list.size(); ++i) {
		ret_str << input_list[i];
		if (i != input_list.size() - 1) {
			ret_str << separator;
		}
	}
	return ret_str.str();
}

string BuildDistinctOnQuery(const vector<string> &cols, const vector<string> &targets, const vector<string> &orders,
                            const string &from_clause) {
	std::ostringstream window;
	window << "row_number() OVER (PARTITION BY " << VecToSeparatedList(targets);
	if (!orders.empty()) {
		window << " ORDER BY " << VecToSeparatedList(orders);
	}
	window << ")";
	const string col_list = VecToSeparatedList(cols);
	std::ostringstream s;
	s << "SELECT " << col_list << " FROM (SELECT " << col_list << ", " << window.str()
	  << " AS _lpts_distinct_on_rn FROM " << from_clause << ") AS _lpts_distinct_on WHERE _lpts_distinct_on_rn = 1";
	return s.str();
}

string JoinConditionsToSQL(const vector<string> &conditions) {
	if (conditions.empty()) {
		return "TRUE";
	}
	return VecToSeparatedList(conditions, " AND ");
}

// Rebuild VARIANT values without storage dictionaries or unused fields retained by extraction.
// Payload types and values are preserved, including inside nested types.
Vector CanonicalizeVariantVector(const Vector &input, idx_t count) {
	Vector result(input.GetType(), count);
	if (input.GetType().id() == LogicalTypeId::VARIANT) {
		VariantUtils::ToVariant(VariantIterator(input), count, result);
		return result;
	}
	// Own nested buffers before replacing their children; callers retain the original vector.
	result.Append(input, count);
	switch (input.GetType().InternalType()) {
	case PhysicalType::STRUCT:
		for (auto &child : StructVector::GetEntries(result)) {
			if (TypeContainsVariant(child.GetType())) {
				child.Reference(CanonicalizeVariantVector(child, count));
			}
		}
		break;
	case PhysicalType::LIST: {
		auto &child = ListVector::GetChildMutable(result);
		child.Reference(CanonicalizeVariantVector(child, child.size()));
		break;
	}
	case PhysicalType::ARRAY: {
		auto &child = ArrayVector::GetChildMutable(result);
		child.Reference(CanonicalizeVariantVector(child, child.size()));
		break;
	}
	default:
		throw InternalException("Unexpected nested VARIANT type");
	}
	return result;
}

bool TypeContainsVariant(const LogicalType &type) {
	switch (type.id()) {
	case LogicalTypeId::VARIANT:
		return true;
	case LogicalTypeId::LIST:
	case LogicalTypeId::ARRAY:
		return TypeContainsVariant(type.id() == LogicalTypeId::ARRAY ? ArrayType::GetChildType(type)
		                                                             : ListType::GetChildType(type));
	case LogicalTypeId::STRUCT:
	case LogicalTypeId::UNION:
	case LogicalTypeId::TUPLE: {
		for (const auto &child : StructType::GetChildTypes(type)) {
			if (TypeContainsVariant(child.second)) {
				return true;
			}
		}
		return false;
	}
	case LogicalTypeId::MAP:
		return TypeContainsVariant(MapType::KeyType(type)) || TypeContainsVariant(MapType::ValueType(type));
	default:
		return false;
	}
}

bool TypeContainsAggregateState(const LogicalType &type) {
	if (type.id() == LogicalTypeId::LEGACY_AGGREGATE_STATE || type.IsAggregateState()) {
		return true;
	}
	switch (type.id()) {
	case LogicalTypeId::LIST:
		return TypeContainsAggregateState(ListType::GetChildType(type));
	case LogicalTypeId::ARRAY:
		return TypeContainsAggregateState(ArrayType::GetChildType(type));
	case LogicalTypeId::STRUCT:
		for (const auto &child : StructType::GetChildTypes(type)) {
			if (TypeContainsAggregateState(child.second)) {
				return true;
			}
		}
		return false;
	case LogicalTypeId::MAP:
		return TypeContainsAggregateState(MapType::KeyType(type)) ||
		       TypeContainsAggregateState(MapType::ValueType(type));
	default:
		return false;
	}
}

bool PlanHasRecursiveCte(const LogicalOperator &op) {
	if (op.type == LogicalOperatorType::LOGICAL_RECURSIVE_CTE) {
		return true;
	}
	for (const auto &child : op.children) {
		if (PlanHasRecursiveCte(*child)) {
			return true;
		}
	}
	return false;
}

bool AstHasRecursiveCte(const AstNode &node) {
	if (node.NodeType() == "RecursiveCte") {
		return true;
	}
	for (const auto &child : node.children) {
		if (AstHasRecursiveCte(*child)) {
			return true;
		}
	}
	return false;
}

string BuildRecursiveCheckQuery(string original_sql, string rewritten_sql, const string &verdict_function) {
	if (!original_sql.empty() && original_sql.back() == ';') {
		original_sql.pop_back();
	}
	if (!rewritten_sql.empty() && rewritten_sql.back() == ';') {
		rewritten_sql.pop_back();
	}
	return "WITH __lpts_orig AS MATERIALIZED (" + original_sql + "), __lpts_rew AS MATERIALIZED (" + rewritten_sql +
	       "), __lpts_chk AS MATERIALIZED (SELECT " + verdict_function +
	       "(NOT EXISTS (SELECT * FROM __lpts_orig EXCEPT ALL SELECT * FROM __lpts_rew) AND "
	       "NOT EXISTS (SELECT * FROM __lpts_rew EXCEPT ALL SELECT * FROM __lpts_orig)) AS ok) "
	       "SELECT o.* FROM __lpts_orig o CROSS JOIN __lpts_chk c";
}

string QuoteIdentifier(const string &identifier) {
	return SQLIdentifier::ToString(identifier);
}

string VecToQuotedIdentifierList(const vector<string> &input_list, const string &separator) {
	std::ostringstream ret_str;
	for (size_t i = 0; i < input_list.size(); ++i) {
		ret_str << QuoteIdentifier(input_list[i]);
		if (i != input_list.size() - 1) {
			ret_str << separator;
		}
	}
	return ret_str.str();
}

string QualifiedTableName(const string &catalog, const string &schema, const string &table_name) {
	return QuoteIdentifier(catalog) + "." + QuoteIdentifier(schema) + "." + QuoteIdentifier(table_name);
}

string DialectVecToQuotedIdentifierList(const vector<string> &input_list, SqlDialect dialect, const string &separator) {
	std::ostringstream ret_str;
	for (size_t i = 0; i < input_list.size(); ++i) {
		ret_str << DialectQuoteIdent(input_list[i], dialect);
		if (i != input_list.size() - 1) {
			ret_str << separator;
		}
	}
	return ret_str.str();
}

string RenderSnapshotSuffix(optional_ptr<AtClause> snapshot, SqlDialect dialect) {
	if (!snapshot) {
		return "";
	}
	if (dialect == SqlDialect::DUCKDB) {
		return " " + snapshot->ToString();
	}
	auto parameter = LowerCopy(snapshot->Unit().GetIdentifierName());
	auto &expression = *snapshot->ExpressionMutable();
	auto value = expression.ToString();
	// DuckDB 2.0 coerces native snapshot versions to UBIGINT in the parsed AT
	// clause. Spark has no UBIGINT type, and VERSION AS OF already defines the
	// value's role, so preserve the original expression without that local cast.
	if (dialect == SqlDialect::SPARK && parameter == "version" &&
	    expression.GetExpressionClass() == ExpressionClass::CAST) {
		auto &cast = expression.Cast<CastExpression>();
		if (!cast.IsTryCast() && StringUtil::CIEquals(cast.TargetType().ToString(), "UBIGINT")) {
			value = cast.Child().ToString();
		}
	}
	if (dialect == SqlDialect::SPARK && (parameter == "version" || parameter == "timestamp")) {
		return (parameter == "version" ? string(" VERSION AS OF ") : string(" TIMESTAMP AS OF ")) + value;
	}
	ThrowLptsNotImplemented("LPTS_UNSUPPORTED_TIME_TRAVEL", dialect, "time_travel", parameter + " => " + value,
	                        "table scan", "no verified time-travel syntax for target dialect");
}

string DialectQualifiedTableName(const string &catalog, const vector<string> &schema_path, const string &table_name,
                                 SqlDialect dialect) {
	if (DialectUsesSingleQuotedTablePath(dialect)) {
		string table_path;
		if (!catalog.empty()) {
			table_path += catalog;
		}
		for (const auto &schema : schema_path) {
			if (!table_path.empty()) {
				table_path += ".";
			}
			table_path += schema;
		}
		if (!table_path.empty()) {
			table_path += ".";
		}
		table_path += table_name;
		return DialectQuoteIdent(table_path, dialect);
	}
	if (DialectUsesSchemaQualifiedTableNames(dialect)) {
		if (schema_path.empty()) {
			return DialectQuoteIdent(table_name, dialect);
		}
		vector<string> path = schema_path;
		path.push_back(table_name);
		return DialectVecToQuotedIdentifierList(path, dialect, ".");
	}
	vector<string> path;
	if (!catalog.empty()) {
		path.push_back(catalog);
	}
	path.insert(path.end(), schema_path.begin(), schema_path.end());
	path.push_back(table_name);
	return DialectVecToQuotedIdentifierList(path, dialect, ".");
}

[[noreturn]] void ThrowLptsNotImplemented(const string &code, SqlDialect dialect, const string &feature_kind,
                                          const string &feature_name, const string &context, const string &reason) {
	throw NotImplementedException("%s: dialect=%s feature=%s name=%s context=%s reason=%s", code,
	                              SqlDialectToString(dialect), feature_kind, feature_name, context, reason);
}

string EscapeSingleQuotes(const string &input) {
	std::stringstream escaped_stream;
	for (char c : input) {
		if (c == '\'') {
			escaped_stream << "''";
		} else {
			escaped_stream << c;
		}
	}
	return escaped_stream.str();
}

string SQLToLowercase(const string &sql) {
	std::stringstream lowercase_stream;
	bool in_string = false;
	for (char c : sql) {
		if (c == '\'') {
			in_string = !in_string;
		}
		if (!in_string) {
			lowercase_stream << (char)tolower(c);
		} else {
			lowercase_stream << c;
		}
	}
	return lowercase_stream.str();
}

void RemoveRedundantWhitespaces(string &query) {
	query = std::regex_replace(query, std::regex("\\s+"), " ");
}

namespace {
bool IsIdentifierChar(char c) {
	return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}
bool IsIdentifierStart(char c) {
	return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}
} // namespace

bool HasGeneratedTablePrefix(const string &name) {
	if (name.size() < 3 || name[0] != 't') {
		return false;
	}
	size_t i = 1;
	while (i < name.size() && name[i] >= '0' && name[i] <= '9') {
		i++;
	}
	return i > 1 && i < name.size() && name[i] == '_';
}

string StripGeneratedTablePrefix(const string &name) {
	if (!HasGeneratedTablePrefix(name)) {
		return name;
	}
	return name.substr(name.find('_') + 1);
}

string SwallowSelfAlias(const string &sql) {
	// Tokenize: single-quoted strings ('o', skipped as operands), double-quoted identifiers ('i'),
	// bare identifiers ('i'), whitespace ('s'), everything else ('o').
	struct Tok {
		char kind;
		string text;
	};
	vector<Tok> toks;
	const size_t n = sql.size();
	size_t i = 0;
	while (i < n) {
		const char c = sql[i];
		if (c == '\'' || c == '"') {
			const char quote = c;
			const size_t start = i++;
			while (i < n) {
				if (sql[i] == quote) {
					if (i + 1 < n && sql[i + 1] == quote) {
						i += 2;
						continue;
					}
					i++;
					break;
				}
				i++;
			}
			toks.push_back({quote == '"' ? 'i' : 'o', sql.substr(start, i - start)});
		} else if (IsIdentifierStart(c)) {
			const size_t start = i++;
			while (i < n && IsIdentifierChar(sql[i])) {
				i++;
			}
			toks.push_back({'i', sql.substr(start, i - start)});
		} else if (c == ' ' || c == '\n' || c == '\t' || c == '\r') {
			const size_t start = i++;
			while (i < n && (sql[i] == ' ' || sql[i] == '\n' || sql[i] == '\t' || sql[i] == '\r')) {
				i++;
			}
			toks.push_back({'s', sql.substr(start, i - start)});
		} else {
			toks.push_back({'o', string(1, c)});
			i++;
		}
	}
	// Collapse "<ident A> AS <ident B>" to "<ident A>" when A and B are textually identical.
	vector<bool> drop(toks.size(), false);
	for (size_t k = 0; k < toks.size(); k++) {
		if (toks[k].kind != 'i' || toks[k].text != "AS") {
			continue;
		}
		long p = static_cast<long>(k) - 1;
		while (p >= 0 && toks[p].kind == 's') {
			p--;
		}
		long q = static_cast<long>(k) + 1;
		while (q < static_cast<long>(toks.size()) && toks[q].kind == 's') {
			q++;
		}
		if (p >= 0 && q < static_cast<long>(toks.size()) && toks[p].kind == 'i' && toks[q].kind == 'i' &&
		    toks[p].text == toks[q].text) {
			for (long m = p + 1; m <= q; m++) {
				drop[m] = true;
			}
		}
	}
	string out;
	out.reserve(sql.size());
	for (size_t k = 0; k < toks.size(); k++) {
		if (!drop[k]) {
			out += toks[k].text;
		}
	}
	return out;
}

string SubstituteColumnTokens(const string &sql, const std::unordered_map<string, string> &replacements) {
	if (replacements.empty()) {
		return sql;
	}
	std::string out;
	out.reserve(sql.size());
	const size_t n = sql.size();
	size_t i = 0;
	while (i < n) {
		const char c = sql[i];
		// Copy quoted string / identifier literals verbatim (handles doubled-quote escapes).
		if (c == '\'' || c == '"') {
			const char quote = c;
			out.push_back(c);
			i++;
			while (i < n) {
				out.push_back(sql[i]);
				if (sql[i] == quote) {
					// Doubled quote ('' or "") is an escaped quote — stay inside the literal.
					if (i + 1 < n && sql[i + 1] == quote) {
						out.push_back(sql[i + 1]);
						i += 2;
						continue;
					}
					i++;
					break;
				}
				i++;
			}
			continue;
		}
		// A struct member after a dereference `(value).member` names a field, not a column: keep it verbatim,
		// bare (Trino) or backtick-quoted (Spark, Hive). Other dialects quote it with '"', copied above.
		const bool after_dereference = out.size() >= 2 && out[out.size() - 2] == ')' && out.back() == '.';
		if (after_dereference && c == '`') {
			out.push_back(c);
			i++;
			while (i < n) {
				out.push_back(sql[i]);
				if (sql[i] == '`') {
					if (i + 1 < n && sql[i + 1] == '`') {
						out.push_back(sql[i + 1]);
						i += 2;
						continue;
					}
					i++;
					break;
				}
				i++;
			}
			continue;
		}
		// Greedily consume a maximal identifier token and try to replace it as a whole.
		if (IsIdentifierStart(c)) {
			const size_t start = i;
			i++;
			while (i < n && IsIdentifierChar(sql[i])) {
				i++;
			}
			const string token = sql.substr(start, i - start);
			auto it = after_dereference ? replacements.end() : replacements.find(token);
			// Do NOT rescan the inserted replacement: append it as-is (single pass, no cascade).
			out += (it != replacements.end()) ? it->second : token;
			continue;
		}
		out.push_back(c);
		i++;
	}
	return out;
}

//===--------------------------------------------------------------------===//
// Nondeterminism heuristic (shared by the lpts_check mode and the SQLStorm benchmark).
//===--------------------------------------------------------------------===//

static string LowerASCII(string input) {
	std::transform(input.begin(), input.end(), input.begin(),
	               [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
	return input;
}

static string NormalizeWhitespaceASCII(const string &input) {
	string result;
	bool last_was_space = true;
	for (char c : input) {
		if (std::isspace(static_cast<unsigned char>(c))) {
			if (!last_was_space) {
				result += ' ';
				last_was_space = true;
			}
			continue;
		}
		result += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
		last_was_space = false;
	}
	if (!result.empty() && result.back() != ' ') {
		result += ' ';
	}
	return " " + result;
}

static bool ContainsNormalizedPhrase(const string &sql, const string &phrase) {
	return NormalizeWhitespaceASCII(sql).find(NormalizeWhitespaceASCII(phrase)) != string::npos;
}

static bool HasFunctionCall(const string &sql, const string &function_name) {
	string lower_sql = LowerASCII(sql);
	string needle = LowerASCII(function_name) + "(";
	// Require a word boundary before the name so a function whose name merely ENDS with `function_name`
	// is not misclassified: an unanchored substring match would treat e.g. `moving_avg(` as `avg(`,
	// `watchlist(` as `list(`, `mystats(` as `stats(`, `know(` as `now(`. A false "nondeterministic"
	// verdict would silently pass a genuinely wrong rewrite in STRICT mode, eroding the wrong=0 invariant.
	size_t pos = lower_sql.find(needle);
	while (pos != string::npos) {
		const char prev = pos == 0 ? '\0' : lower_sql[pos - 1];
		const bool ident_char = (prev >= 'a' && prev <= 'z') || (prev >= '0' && prev <= '9') || prev == '_';
		if (!ident_char) {
			return true;
		}
		pos = lower_sql.find(needle, pos + 1);
	}
	return false;
}

static bool HasWindowFunctionCall(const string &sql, const string &function_name) {
	return HasFunctionCall(sql, function_name) && ContainsNormalizedPhrase(sql, "over");
}

static bool HasIdentifierToken(const string &sql, const string &identifier) {
	for (idx_t pos = 0; pos < sql.size();) {
		idx_t end;
		if (TryReadSkippableSqlSpan(sql, pos, end)) {
			pos = end;
			continue;
		}
		if (MatchesKeywordAt(sql, pos, identifier)) {
			return true;
		}
		pos++;
	}
	return false;
}

bool HasWallClockFunctionSQL(const string &sql) {
	return HasFunctionCall(sql, "now") || HasIdentifierToken(sql, "current_timestamp") ||
	       HasIdentifierToken(sql, "current_date") || HasIdentifierToken(sql, "current_time") ||
	       HasFunctionCall(sql, "get_current_timestamp") || HasFunctionCall(sql, "transaction_timestamp") ||
	       HasFunctionCall(sql, "current_localtimestamp") || HasFunctionCall(sql, "current_localtime");
}

bool IsLikelyNondeterministicSQL(const string &sql, string &reason) {
	// Order-sensitive aggregates (string_agg, group_concat, listagg, list, array_agg) concatenate/collect
	// their inputs in an order that is only fully defined when an in-aggregate ORDER BY names a UNIQUE key.
	// We cannot prove uniqueness from the SQL text, and a non-total ORDER BY (or none at all) leaves the
	// result order input-dependent — so the original and LPTS-rewritten plans may legitimately disagree on
	// the concatenation order. Treat any use as potentially nondeterministic, ordered or not.
	if (HasFunctionCall(sql, "string_agg") || HasFunctionCall(sql, "group_concat")) {
		reason = "order-sensitive aggregate (string_agg/group_concat) may have a non-total ordering";
		return true;
	}
	if (HasFunctionCall(sql, "listagg")) {
		reason = "order-sensitive aggregate (listagg) may have a non-total ordering";
		return true;
	}
	if (HasFunctionCall(sql, "list") || HasFunctionCall(sql, "array_agg")) {
		reason = "order-sensitive aggregate (list/array_agg) may have a non-total ordering";
		return true;
	}
	if (HasFunctionCall(sql, "random")) {
		reason = "volatile random() expression";
		return true;
	}
	// Volatile/non-reproducible scalar functions: random UUIDs and the debug stats() summary (depends on
	// storage layout / cardinality estimates), which differ between the original and rewritten plans.
	if (HasFunctionCall(sql, "uuid") || HasFunctionCall(sql, "uuidv4") || HasFunctionCall(sql, "uuidv7") ||
	    HasFunctionCall(sql, "gen_random_uuid")) {
		reason = "volatile UUID generator";
		return true;
	}
	if (HasFunctionCall(sql, "stats")) {
		reason = "stats() depends on storage layout / statistics";
		return true;
	}
	// Stateful sequence access: nextval advances the sequence, so the original and the rewritten plan
	// (which may reference it a different number of times) observe different values.
	if (HasFunctionCall(sql, "nextval") || HasFunctionCall(sql, "currval")) {
		reason = "sequence access (nextval/currval) is stateful";
		return true;
	}
	// Wall-clock / transaction-time functions return a value that depends on when they run.
	if (HasWallClockFunctionSQL(sql)) {
		reason = "wall-clock/transaction time function";
		return true;
	}
	if (HasWindowFunctionCall(sql, "row_number")) {
		reason = "row_number over potentially tied ordering keys";
		return true;
	}
	if (HasWindowFunctionCall(sql, "rank")) {
		reason = "rank over potentially tied ordering keys";
		return true;
	}
	if (HasWindowFunctionCall(sql, "dense_rank")) {
		reason = "dense_rank over potentially tied ordering keys";
		return true;
	}
	if (HasWindowFunctionCall(sql, "lag") || HasWindowFunctionCall(sql, "lead") ||
	    HasWindowFunctionCall(sql, "first_value") || HasWindowFunctionCall(sql, "last_value") ||
	    HasWindowFunctionCall(sql, "nth_value")) {
		reason = "window function over potentially tied ordering keys";
		return true;
	}
	if (ContainsNormalizedPhrase(sql, "using sample") || ContainsNormalizedPhrase(sql, "tablesample")) {
		reason = "row sampling (USING SAMPLE/TABLESAMPLE) returns a nondeterministic subset";
		return true;
	}
	// Row-count limiting (LIMIT/OFFSET/FETCH) selects an unspecified subset unless the input has a total
	// order: with no ORDER BY the chosen rows are arbitrary, and with a non-total ORDER BY the boundary
	// rows can tie. Either way the result bag is not guaranteed, so treat any such query as nondeterministic.
	if (ContainsNormalizedPhrase(sql, "limit") || ContainsNormalizedPhrase(sql, "offset") ||
	    ContainsNormalizedPhrase(sql, "fetch first") || ContainsNormalizedPhrase(sql, "fetch next")) {
		reason = "LIMIT/OFFSET/FETCH selects an unspecified subset of rows";
		return true;
	}
	// Floating aggregates whose exact (bit-for-bit) result depends on the summation/evaluation order, which
	// the original and LPTS-rewritten plans need not share. Includes the fast variants (favg/fsum), the
	// covariance/correlation family (corr/covar_*), the regression family (regr_*), and higher moments
	// (skewness/kurtosis/sem). NOTE: several of these were previously matched only by accident by the
	// unanchored substring matcher (favg via "avg", covar_pop/covar_samp via "var_pop"/"var_samp"); now that
	// HasFunctionCall is word-boundary anchored, they must be listed explicitly.
	if (HasFunctionCall(sql, "avg") || HasFunctionCall(sql, "favg") || HasFunctionCall(sql, "mean") ||
	    HasFunctionCall(sql, "fsum") || HasFunctionCall(sql, "kahan_sum") || HasFunctionCall(sql, "sumkahan") ||
	    HasFunctionCall(sql, "geomean") || HasFunctionCall(sql, "stddev") || HasFunctionCall(sql, "stddev_pop") ||
	    HasFunctionCall(sql, "stddev_samp") || HasFunctionCall(sql, "variance") || HasFunctionCall(sql, "var_pop") ||
	    HasFunctionCall(sql, "var_samp") || HasFunctionCall(sql, "corr") || HasFunctionCall(sql, "covar_pop") ||
	    HasFunctionCall(sql, "covar_samp") || HasFunctionCall(sql, "sem") || HasFunctionCall(sql, "skewness") ||
	    HasFunctionCall(sql, "kurtosis") || HasFunctionCall(sql, "kurtosis_pop") || HasFunctionCall(sql, "entropy") ||
	    HasFunctionCall(sql, "regr_avgx") || HasFunctionCall(sql, "regr_avgy") ||
	    HasFunctionCall(sql, "regr_intercept") || HasFunctionCall(sql, "regr_r2") ||
	    HasFunctionCall(sql, "regr_slope") || HasFunctionCall(sql, "regr_sxx") || HasFunctionCall(sql, "regr_sxy") ||
	    HasFunctionCall(sql, "regr_syy")) {
		reason = "strict floating aggregate equality may depend on evaluation order";
		return true;
	}
	// An aggregate with an in-argument ORDER BY (e.g. `sum(x ORDER BY y)`) sorts its inputs before
	// combining; for floating-point sums/products that makes the exact result depend on the ordering,
	// which the original and rewritten plans need not share.
	{
		static const std::regex ordered_float_agg(R"(\b(sum|product|geomean|fsum|kahan_sum)\s*\([^()]*\border\s+by\b)",
		                                          std::regex::icase);
		if (std::regex_search(sql, ordered_float_agg)) {
			reason = "ordered floating aggregate result may depend on summation order";
			return true;
		}
	}
	// Approximate aggregates (sketch/sample based) are not guaranteed to return the same value twice, so the
	// original and LPTS-rewritten plans may legitimately disagree.
	if (HasFunctionCall(sql, "approx_quantile") || HasFunctionCall(sql, "approx_count_distinct") ||
	    HasFunctionCall(sql, "reservoir_quantile") || HasFunctionCall(sql, "approx_top_k")) {
		reason = "approximate aggregate result is not exactly reproducible";
		return true;
	}
	// A raw exported aggregate STATE materialized as bytes — e.g. `(sum(x) EXPORT_STATE)::BLOB` — serializes
	// implementation-defined state memory (which can include uninitialized padding), so its exact bytes are
	// not reproducible between two executions of the same query. A finalize()/combine() over the state IS
	// deterministic and is not flagged (those queries pass the round-trip check). The translation itself is
	// faithful; only the serialized-state bytes are non-reproducible.
	{
		const string lower = LowerASCII(sql);
		if (lower.find("export_state") != string::npos && lower.find("blob") != string::npos) {
			reason = "raw exported aggregate state materialized as BLOB is not byte-reproducible";
			return true;
		}
	}
	return false;
}

} // namespace duckdb
