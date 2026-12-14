#include "lpts_date_format.hpp"
#include "lpts_helpers.hpp"

#include <cctype>

namespace duckdb {

static void ThrowUnsupportedInputDialectFeature(SqlDialect dialect, const string &feature_name, const string &reason) {
	throw NotImplementedException("LPTS_UNSUPPORTED_INPUT_DIALECT_FEATURE: dialect=%s feature=%s reason=%s",
	                              SqlDialectToString(dialect), feature_name, reason);
}

// Input and output tokens are deliberately independent. For instance, MySQL's %M
// means a month name, while DuckDB's %M means minutes.
using PercentTokens = unordered_map<char, string>;

static string ConvertPercentDateFormat(const string &format, SqlDialect dialect, const PercentTokens &tokens,
                                       bool to_duckdb) {
	string result;
	for (idx_t i = 0; i < format.size(); i++) {
		if (format[i] != '%') {
			result += format[i];
			continue;
		}
		const bool trailing = ++i == format.size();
		const char specifier = trailing ? '\0' : format[i];
		const auto token = tokens.find(specifier);
		if (token != tokens.end()) {
			result += token->second;
			continue;
		}
		if (to_duckdb) {
			if (trailing) {
				ThrowUnsupportedInputDialectFeature(dialect, "date_format_token",
				                                    "trailing '%' has no DuckDB equivalent");
			}
			ThrowUnsupportedInputDialectFeature(dialect, "%" + string(1, specifier),
			                                    "no verified DuckDB date format equivalent");
		}
		const string name = specifier == '\0' ? "<trailing %>" : "%" + string(1, specifier);
		ThrowLptsNotImplemented("LPTS_UNSUPPORTED_DATE_FORMAT_TOKEN", dialect, "date_format_token", name,
		                        "date format conversion", "no verified equivalent token for target dialect");
	}
	return result;
}

bool TryConvertDuckDBDateFormatForDialect(const string &format, SqlDialect dialect, string &result) {
	static const PercentTokens java = {{'Y', "yyyy"},   {'y', "yy"},  {'m', "MM"},   {'d', "dd"},
	                                   {'H', "HH"},     {'I', "hh"},  {'M', "mm"},   {'S', "ss"},
	                                   {'f', "SSSSSS"}, {'z', "Z"},   {'Z', "z"},    {'a', "EEE"},
	                                   {'A', "EEEE"},   {'b', "MMM"}, {'B', "MMMM"}, {'%', "%"}};
	static const PercentTokens postgres = {{'Y', "YYYY"}, {'y', "YY"},      {'m', "MM"},    {'d', "DD"},
	                                       {'H', "HH24"}, {'I', "HH12"},    {'M', "MI"},    {'S', "SS"},
	                                       {'f', "US"},   {'z', "TZH:TZM"}, {'Z', "TZ"},    {'a', "Dy"},
	                                       {'A', "Day"},  {'b', "Mon"},     {'B', "Month"}, {'%', "%"}};
	static const PercentTokens snowflake = {{'Y', "YYYY"}, {'y', "YY"},     {'m', "MM"},   {'d', "DD"},
	                                        {'H', "HH24"}, {'I', "HH12"},   {'M', "MI"},   {'S', "SS"},
	                                        {'f', "FF6"},  {'z', "TZHTZM"}, {'Z', "TZH"},  {'a', "DY"},
	                                        {'A', "DY"},   {'b', "MON"},    {'B', "MMMM"}, {'%', "%"}};
	static const PercentTokens mysql = {{'Y', "%Y"}, {'y', "%y"}, {'m', "%m"}, {'d', "%d"}, {'H', "%H"},
	                                    {'I', "%h"}, {'M', "%i"}, {'S', "%s"}, {'f', "%f"}, {'j', "%j"},
	                                    {'p', "%p"}, {'U', "%U"}, {'w', "%w"}, {'a', "%a"}, {'W', "%W"},
	                                    {'A', "%W"}, {'b', "%b"}, {'B', "%M"}, {'%', "%%"}};

	const PercentTokens *tokens;
	switch (dialect) {
	case SqlDialect::SPARK:
	case SqlDialect::HIVE:
		tokens = &java;
		break;
	case SqlDialect::POSTGRES:
	case SqlDialect::REDSHIFT:
		tokens = &postgres;
		break;
	case SqlDialect::SNOWFLAKE:
		tokens = &snowflake;
		break;
	case SqlDialect::MYSQL_MARIADB:
		tokens = &mysql;
		break;
	default:
		return false;
	}
	result = ConvertPercentDateFormat(format, dialect, *tokens, /*to_duckdb=*/false);
	return true;
}

static bool MatchesCaseInsensitiveToken(const string &format, idx_t pos, const string &token) {
	if (pos + token.size() > format.size()) {
		return false;
	}
	for (idx_t i = 0; i < token.size(); i++) {
		if (std::tolower(static_cast<unsigned char>(format[pos + i])) !=
		    std::tolower(static_cast<unsigned char>(token[i]))) {
			return false;
		}
	}
	return true;
}

static string ConvertTokenDateFormatToDuckDB(const string &format, SqlDialect dialect,
                                             const vector<pair<string, string>> &tokens, bool case_sensitive) {
	string result;
	for (idx_t i = 0; i < format.size();) {
		bool matched = false;
		for (const auto &token : tokens) {
			bool token_matches = case_sensitive ? format.substr(i, token.first.size()) == token.first
			                                    : MatchesCaseInsensitiveToken(format, i, token.first);
			if (token_matches) {
				result += token.second;
				i += token.first.size();
				matched = true;
				break;
			}
		}
		if (matched) {
			continue;
		}
		if (std::isalpha(static_cast<unsigned char>(format[i]))) {
			ThrowUnsupportedInputDialectFeature(dialect, "date_format_token",
			                                    "no verified DuckDB equivalent for token near '" +
			                                        format.substr(i, MinValue<idx_t>(8, format.size() - i)) + "'");
		}
		result += format[i++];
	}
	return result;
}

static string ConvertJavaDateFormatToDuckDB(const string &format, SqlDialect dialect) {
	static const vector<pair<string, string>> tokens = {
	    {"SSSSSS", "%f"}, {"yyyy", "%Y"}, {"YYYY", "%Y"}, {"MMMM", "%B"}, {"MMM", "%b"}, {"EEE", "%a"},
	    {"SSS", "%f"},    {"yy", "%y"},   {"YY", "%y"},   {"MM", "%m"},   {"dd", "%d"},  {"HH", "%H"},
	    {"hh", "%I"},     {"mm", "%M"},   {"ss", "%S"},   {"a", "%p"}};
	return ConvertTokenDateFormatToDuckDB(format, dialect, tokens, true);
}

static string ConvertPostgresDateFormatToDuckDB(const string &format, SqlDialect dialect) {
	static const vector<pair<string, string>> tokens = {{"YYYY", "%Y"}, {"HH24", "%H"}, {"HH12", "%I"}, {"MONTH", "%B"},
	                                                    {"MON", "%b"},  {"MI", "%M"},   {"SS", "%S"},   {"US", "%f"},
	                                                    {"YY", "%y"},   {"MM", "%m"},   {"DD", "%d"}};
	return ConvertTokenDateFormatToDuckDB(format, dialect, tokens, false);
}

static string ConvertSnowflakeDateFormatToDuckDB(const string &format, SqlDialect dialect) {
	static const vector<pair<string, string>> tokens = {{"YYYY", "%Y"}, {"HH24", "%H"}, {"HH12", "%I"}, {"MONTH", "%B"},
	                                                    {"MON", "%b"},  {"FF6", "%f"},  {"FF", "%f"},   {"MI", "%M"},
	                                                    {"SS", "%S"},   {"YY", "%y"},   {"MM", "%m"},   {"DD", "%d"}};
	return ConvertTokenDateFormatToDuckDB(format, dialect, tokens, false);
}

string ConvertInputDateFormatToDuckDB(const string &format, SqlDialect dialect, InputDateFormatStyle style) {
	static const PercentTokens mysql = {{'Y', "%Y"}, {'y', "%y"}, {'m', "%m"}, {'d', "%d"}, {'H', "%H"}, {'I', "%I"},
	                                    {'f', "%f"}, {'j', "%j"}, {'p', "%p"}, {'U', "%U"}, {'w', "%w"}, {'%', "%%"},
	                                    {'i', "%M"}, {'s', "%S"}, {'S', "%S"}, {'b', "%b"}, {'M', "%B"}};
	static const PercentTokens bigquery = {{'Y', "%Y"}, {'y', "%y"}, {'m', "%m"}, {'d', "%d"}, {'H', "%H"}, {'I', "%I"},
	                                       {'M', "%M"}, {'S', "%S"}, {'f', "%f"}, {'j', "%j"}, {'p', "%p"}, {'U', "%U"},
	                                       {'w', "%w"}, {'%', "%%"}, {'b', "%b"}, {'B', "%B"}};
	switch (style) {
	case InputDateFormatStyle::MYSQL_PERCENT:
		return ConvertPercentDateFormat(format, dialect, mysql, /*to_duckdb=*/true);
	case InputDateFormatStyle::BIGQUERY_PERCENT:
		return ConvertPercentDateFormat(format, dialect, bigquery, /*to_duckdb=*/true);
	case InputDateFormatStyle::JAVA:
		return ConvertJavaDateFormatToDuckDB(format, dialect);
	case InputDateFormatStyle::POSTGRES:
		return ConvertPostgresDateFormatToDuckDB(format, dialect);
	case InputDateFormatStyle::SNOWFLAKE:
		return ConvertSnowflakeDateFormatToDuckDB(format, dialect);
	default:
		throw InternalException("unknown input date format style");
	}
}

} // namespace duckdb
