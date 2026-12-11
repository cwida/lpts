#include "sql_dialect.hpp"
#include "lpts_helpers.hpp"

#include "duckdb/common/sql_identifier.hpp"

namespace duckdb {

SqlDialect ParseSqlDialectSetting(const string &value, const string &setting_name) {
	string normalized = SQLToLowercase(value);
	if (normalized == "duckdb") {
		return SqlDialect::DUCKDB;
	}
	if (normalized == "postgres" || normalized == "postgresql") {
		return SqlDialect::POSTGRES;
	}
	if (normalized == "feldera") {
		return SqlDialect::FELDERA;
	}
	if (normalized == "spark") {
		return SqlDialect::SPARK;
	}
	if (normalized == "hive") {
		return SqlDialect::HIVE;
	}
	if (normalized == "trino" || normalized == "presto") {
		return SqlDialect::TRINO_PRESTO;
	}
	if (normalized == "snowflake") {
		return SqlDialect::SNOWFLAKE;
	}
	if (normalized == "bigquery" || normalized == "bq") {
		return SqlDialect::BIGQUERY;
	}
	if (normalized == "redshift") {
		return SqlDialect::REDSHIFT;
	}
	if (normalized == "mysql" || normalized == "mariadb") {
		return SqlDialect::MYSQL_MARIADB;
	}
	throw InvalidInputException(
	    "Unknown %s '%s'. Valid values: 'duckdb', 'postgres', 'feldera', 'spark', 'hive', 'trino', 'presto', "
	    "'snowflake', 'bigquery', 'redshift', 'mysql', 'mariadb'",
	    setting_name, value);
}

SqlDialect ParseSqlDialect(const string &value) {
	return ParseSqlDialectSetting(value, "lpts_dialect");
}

string SqlDialectToString(SqlDialect dialect) {
	switch (dialect) {
	case SqlDialect::DUCKDB:
		return "duckdb";
	case SqlDialect::POSTGRES:
		return "postgres";
	case SqlDialect::FELDERA:
		return "feldera";
	case SqlDialect::SPARK:
		return "spark";
	case SqlDialect::HIVE:
		return "hive";
	case SqlDialect::TRINO_PRESTO:
		return "trino_presto";
	case SqlDialect::SNOWFLAKE:
		return "snowflake";
	case SqlDialect::BIGQUERY:
		return "bigquery";
	case SqlDialect::REDSHIFT:
		return "redshift";
	case SqlDialect::MYSQL_MARIADB:
		return "mysql_mariadb";
	default:
		return "unknown";
	}
}

bool DialectUsesBacktickQuotedIdentifiers(SqlDialect dialect) {
	return dialect == SqlDialect::SPARK || dialect == SqlDialect::HIVE || dialect == SqlDialect::BIGQUERY ||
	       dialect == SqlDialect::MYSQL_MARIADB;
}

bool DialectUsesUnqualifiedTableNames(SqlDialect dialect) {
	return dialect == SqlDialect::POSTGRES || dialect == SqlDialect::FELDERA || dialect == SqlDialect::REDSHIFT;
}

bool DialectUsesSchemaQualifiedTableNames(SqlDialect dialect) {
	return dialect == SqlDialect::HIVE || dialect == SqlDialect::MYSQL_MARIADB;
}

bool DialectUsesSingleQuotedTablePath(SqlDialect dialect) {
	return dialect == SqlDialect::BIGQUERY;
}

bool DialectUsesBackslashStringEscapes(SqlDialect dialect) {
	return dialect == SqlDialect::SPARK || dialect == SqlDialect::HIVE || dialect == SqlDialect::BIGQUERY ||
	       dialect == SqlDialect::MYSQL_MARIADB || dialect == SqlDialect::SNOWFLAKE || dialect == SqlDialect::REDSHIFT;
}

static string QuoteLiteral(const string &value, SqlDialect dialect, char quote) {
	const bool backslash_escapes = DialectUsesBackslashStringEscapes(dialect);
	const bool doubled_quote = !backslash_escapes || dialect == SqlDialect::MYSQL_MARIADB ||
	                           dialect == SqlDialect::SNOWFLAKE || dialect == SqlDialect::REDSHIFT;
	string result;
	result.reserve(value.size() + 2);
	result += quote;
	for (char c : value) {
		if (c == '\0') {
			if (dialect == SqlDialect::SPARK) {
				result += "\\u0000";
			} else if (dialect == SqlDialect::BIGQUERY) {
				result += "\\x00";
			} else {
				ThrowLptsNotImplemented("LPTS_UNSUPPORTED_LITERAL", dialect, "type", "VARCHAR", "DialectQuoteString",
				                        "cannot represent a NUL in a string literal");
			}
		} else if (c == quote) {
			result += doubled_quote ? quote : '\\';
			result += quote;
		} else if (c == '\\' && backslash_escapes) {
			result += "\\\\";
		} else if (c == '\n' && dialect == SqlDialect::BIGQUERY) {
			result += "\\n";
		} else if (c == '\r' && dialect == SqlDialect::BIGQUERY) {
			result += "\\r";
		} else {
			result += c;
		}
	}
	result += quote;
	return result;
}

string DialectQuoteString(const string &value, SqlDialect dialect) {
	return QuoteLiteral(value, dialect, '\'');
}

idx_t DialectSkipQuotedToken(const string &sql, idx_t pos, SqlDialect dialect) {
	if (pos >= sql.size()) {
		return pos;
	}
	const char quote = sql[pos];
	if (quote != '\'' && quote != '"' && (quote != '`' || !DialectUsesBacktickQuotedIdentifiers(dialect))) {
		return pos;
	}
	const bool bigquery_identifier = quote == '`' && dialect == SqlDialect::BIGQUERY;
	const bool backslash_escapes = bigquery_identifier || (quote == '\'' && DialectUsesBackslashStringEscapes(dialect));
	idx_t i = pos + 1;
	while (i < sql.size()) {
		if (backslash_escapes && sql[i] == '\\') {
			i += 2;
			continue;
		}
		if (sql[i] == quote) {
			if (!bigquery_identifier && i + 1 < sql.size() && sql[i + 1] == quote) {
				i += 2;
				continue;
			}
			return i + 1;
		}
		i++;
	}
	return sql.size();
}

string DialectQuoteIdent(const string &name, SqlDialect dialect) {
	// A NUL byte cannot appear in a SQL string at all — the parser stops at it, no quoting can express
	// it. Such identifiers (e.g. CSV headers from fuzzed files) are untranslatable.
	if (name.find('\0') != string::npos) {
		ThrowLptsNotImplemented("LPTS_UNSUPPORTED_IDENTIFIER", dialect, "identifier", "<contains NUL byte>",
		                        "DialectQuoteIdent", "an identifier containing a NUL byte cannot be written in SQL");
	}
	if (dialect == SqlDialect::BIGQUERY) {
		return QuoteLiteral(name, dialect, '`');
	}
	if (DialectUsesBacktickQuotedIdentifiers(dialect)) {
		std::ostringstream out;
		out << '`';
		for (char c : name) {
			if (c == '`') {
				out << '`' << '`';
			} else {
				out << c;
			}
		}
		out << '`';
		return out.str();
	}
	return SQLIdentifier::ToString(name);
}

} // namespace duckdb
