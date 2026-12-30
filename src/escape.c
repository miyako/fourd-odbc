/*
 * fourd-odbc - from the application's SQL to 4D's.
 *
 * Everything here works on a list of tokens, so that nothing inside a string, a
 * [name] or a comment is ever mistaken for SQL.
 *
 * Copyright (c) 2026 Keisuke Miyako
 * SPDX-License-Identifier: MIT
 */
#include "driver.h"

static bool is_word_char(char c)
{
	return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '$'
		|| (unsigned char)c >= 0x80;
}

static bool is_digit(char c)
{
	return c >= '0' && c <= '9';
}

static size_t skip_quoted(const char *sql, size_t i, char quote)
{
	/* A doubled quote is part of the text. */
	for (i++; sql[i]; i++) {
		if (sql[i] == quote) {
			if (sql[i + 1] != quote) {
				return i + 1;
			}
			i++;
		}
	}
	return i;
}

Tokens tokenize(const char *sql)
{
	Tokens tokens = {NULL, 0};
	int capacity = 0, depth = 0;
	size_t i = 0;

	while (sql[i]) {
		char c = sql[i];
		Token token = {T_OTHER, i, i + 1, 0};

		if (c == ' ' || (c >= '\t' && c <= '\r')) {
			i++;
			continue;
		}
		if (c == '-' && sql[i + 1] == '-') {
			i += strcspn(sql + i, "\n");
			continue;
		}
		if (c == '/' && sql[i + 1] == '*') {
			const char *end = strstr(sql + i + 2, "*/");

			i = end ? (size_t)(end - sql) + 2 : strlen(sql);
			continue;
		}
		if (c == '\'') {
			token.kind = T_STRING;
			token.end = skip_quoted(sql, i, c);
		} else if (c == '"') {
			token.kind = T_QUOTED;
			token.end = skip_quoted(sql, i, c);
		} else if (c == '[') {
			token.kind = T_NAME;
			token.end = i + strcspn(sql + i, "]");
			token.end += sql[token.end] != '\0';
		} else if (c == '?') {
			token.kind = T_MARK;
		} else if (is_digit(c) || (c == '.' && is_digit(sql[i + 1]))) {
			token.kind = T_NUMBER;
			while (is_word_char(sql[token.end]) || sql[token.end] == '.') {
				token.end++;
			}
		} else if (is_word_char(c)) {
			token.kind = T_WORD;
			while (is_word_char(sql[token.end])) {
				token.end++;
			}
		}
		if (c == ')' && token.kind == T_OTHER) {
			depth--;
		}
		token.depth = depth;
		if (c == '(' && token.kind == T_OTHER) {
			depth++;
		}
		if (tokens.count == capacity) {
			capacity = capacity ? capacity * 2 : 64;
			tokens.items = xrealloc(tokens.items, (size_t)capacity * sizeof(Token));
		}
		tokens.items[tokens.count++] = token;
		i = token.end;
	}
	return tokens;
}

bool token_is(const char *sql, const Token *token, const char *text)
{
	size_t n = strlen(text);

	return (token->kind == T_WORD || token->kind == T_OTHER) && token->end - token->start == n
		&& ascii_ncasecmp(sql + token->start, text, n) == 0;
}

static bool at_is(const char *sql, const Tokens *t, int i, const char *text)
{
	return i >= 0 && i < t->count && token_is(sql, &t->items[i], text);
}

static bool one_of(const char *sql, const Token *token, const char *const *words)
{
	for (; *words; words++) {
		if (token_is(sql, token, *words)) {
			return true;
		}
	}
	return false;
}

/* ------------------------------------------------------------------------ */
/* Escapes and quotes                                                       */
/* ------------------------------------------------------------------------ */

/* ODBC's functions, and what 4D calls them. All were tried with 4D 21.2; the
 * same names are reported by SQLGetInfo. */
static const struct {
	const char *odbc, *fourd;
} functions[] = {
	{"ASCII", "ASCII"}, {"BIT_LENGTH", "BIT_LENGTH"}, {"CHAR", "CHAR"}, {"CHAR_LENGTH", "CHAR_LENGTH"},
	{"CHARACTER_LENGTH", "CHAR_LENGTH"}, {"CONCAT", "CONCAT"}, {"INSERT", "INSERT"}, {"LCASE", "LOWER"},
	{"LEFT", "LEFT"}, {"LENGTH", "LENGTH"}, {"LOCATE", "LOCATE"}, {"LTRIM", "LTRIM"},
	{"OCTET_LENGTH", "OCTET_LENGTH"}, {"POSITION", "POSITION"}, {"REPEAT", "REPEAT"}, {"REPLACE", "REPLACE"},
	{"RIGHT", "RIGHT"}, {"RTRIM", "RTRIM"}, {"SPACE", "SPACE"}, {"SUBSTRING", "SUBSTRING"}, {"UCASE", "UPPER"},
	{"ABS", "ABS"}, {"ACOS", "ACOS"}, {"ASIN", "ASIN"}, {"ATAN", "ATAN"}, {"ATAN2", "ATAN2"},
	{"CEILING", "CEILING"}, {"COS", "COS"}, {"COT", "COT"}, {"DEGREES", "DEGREES"}, {"EXP", "EXP"},
	{"FLOOR", "FLOOR"}, {"LOG", "LOG"}, {"LOG10", "LOG10"}, {"MOD", "MOD"}, {"PI", "PI"}, {"POWER", "POWER"},
	{"RADIANS", "RADIANS"}, {"RAND", "RAND"}, {"ROUND", "ROUND"}, {"SIGN", "SIGN"}, {"SIN", "SIN"},
	{"SQRT", "SQRT"}, {"TAN", "TAN"}, {"TRUNCATE", "TRUNCATE"},
	{"CURRENT_DATE", "CURRENT_DATE"}, {"CURRENT_TIME", "CURRENT_TIME"}, {"CURRENT_TIMESTAMP", "CURRENT_TIMESTAMP"},
	{"CURDATE", "CURDATE"}, {"CURTIME", "CURTIME"}, {"NOW", "CURRENT_TIMESTAMP"}, {"DAYNAME", "DAYNAME"},
	{"DAYOFMONTH", "DAYOFMONTH"}, {"DAYOFWEEK", "DAYOFWEEK"}, {"DAYOFYEAR", "DAYOFYEAR"}, {"EXTRACT", "EXTRACT"},
	{"HOUR", "HOUR"}, {"MINUTE", "MINUTE"}, {"MONTH", "MONTH"}, {"MONTHNAME", "MONTHNAME"},
	{"QUARTER", "QUARTER"}, {"SECOND", "SECOND"}, {"WEEK", "WEEK"}, {"YEAR", "YEAR"},
	{"IFNULL", "COALESCE"},
};

/* The types that CAST takes. */
static const struct {
	const char *odbc, *fourd;
} cast_types[] = {
	{"SQL_CHAR", "VARCHAR"}, {"SQL_VARCHAR", "VARCHAR"}, {"SQL_WCHAR", "VARCHAR"}, {"SQL_WVARCHAR", "VARCHAR"},
	{"SQL_LONGVARCHAR", "CLOB"}, {"SQL_WLONGVARCHAR", "CLOB"}, {"SQL_BIT", "BOOLEAN"},
	{"SQL_TINYINT", "INT16"}, {"SQL_SMALLINT", "INT16"}, {"SQL_INTEGER", "INT"}, {"SQL_BIGINT", "INT64"},
	{"SQL_REAL", "REAL"}, {"SQL_FLOAT", "REAL"}, {"SQL_DOUBLE", "REAL"}, {"SQL_DECIMAL", "REAL"}, {"SQL_NUMERIC", "REAL"},
	{"SQL_DATE", "TIMESTAMP"}, {"SQL_TYPE_DATE", "TIMESTAMP"}, {"SQL_TIMESTAMP", "TIMESTAMP"},
	{"SQL_TYPE_TIMESTAMP", "TIMESTAMP"}, {"SQL_TIME", "INTERVAL"}, {"SQL_TYPE_TIME", "INTERVAL"},
};

typedef struct {
	const char *sql;
	Tokens tokens;
	bool escapes, quotes;
	const char **state;
	char *error;
	bool failed;
} Translation;

static void fail(Translation *t, const char *state, const char *format, const char *name, size_t length)
{
	if (!t->failed) {
		t->failed = true;
		*t->state = state;
		snprintf(t->error, 160, format, (int)(length > 40 ? 40 : length), name);
	}
}

static void emit(Translation *t, int from, int to, Str *out);

static void emit_token(Translation *t, int i, Str *out)
{
	const Token *token = &t->tokens.items[i];
	size_t p;

	if (token->kind != T_QUOTED || !t->quotes) {
		str_add(out, t->sql + token->start, token->end - token->start);
		return;
	}
	str_puts(out, "[");
	for (p = token->start + 1; p + 1 < token->end; p++) {
		if (t->sql[p] == ']') {
			fail(t, "42000", "4D has no way to write a name with a bracket in it%.*s", "", 0);
		}
		str_add(out, t->sql + p, 1);
		p += t->sql[p] == '"';
	}
	str_puts(out, "]");
}

/* The index of the "}" that closes the "{" at `open`, or -1. */
static int closing_brace(const Translation *t, int open)
{
	int i, level = 0;

	for (i = open; i < t->tokens.count; i++) {
		level += token_is(t->sql, &t->tokens.items[i], "{") ? 1 : token_is(t->sql, &t->tokens.items[i], "}") ? -1 : 0;
		if (level == 0) {
			return i;
		}
	}
	return -1;
}

static void emit_function(Translation *t, int first, int last, Str *out)
{
	const Token *name = &t->tokens.items[first];
	const Tokens *tokens = &t->tokens;
	size_t i;
	int j, comma = -1;

	if (first >= last || name->kind != T_WORD) {
		fail(t, "42000", "Malformed {fn} escape%.*s", "", 0);
		return;
	}
	if (token_is(t->sql, name, "CONVERT")) { /* CONVERT(value, SQL_TYPE) */
		for (j = first + 2; j < last - 1; j++) {
			if (token_is(t->sql, &tokens->items[j], ",") && tokens->items[j].depth == name->depth + 1) {
				comma = j;
			}
		}
		for (i = 0; comma > 0 && comma + 3 == last && i < sizeof(cast_types) / sizeof(cast_types[0]); i++) {
			if (token_is(t->sql, &tokens->items[comma + 1], cast_types[i].odbc)) {
				str_puts(out, "CAST(");
				emit(t, first + 2, comma, out);
				str_puts(out, " AS ");
				str_puts(out, cast_types[i].fourd);
				str_puts(out, ")");
				return;
			}
		}
		fail(t, "HYC00", "4D cannot convert to this type in SQL%.*s", "", 0);
		return;
	}
	for (i = 0; i < sizeof(functions) / sizeof(functions[0]); i++) {
		if (token_is(t->sql, name, functions[i].odbc)) {
			str_puts(out, functions[i].fourd);
			if (first + 1 == last) {
				str_puts(out, "()"); /* {fn CURRENT_DATE}: 4D wants the parentheses */
			} else {
				emit(t, first + 1, last, out);
			}
			return;
		}
	}
	fail(t, "HYC00", "4D has no function like %.*s", t->sql + name->start, name->end - name->start);
}

/* A date or time literal is a string in 4D, with milliseconds at most. */
static void emit_literal(Translation *t, const Token *text, Str *out)
{
	const char *start = t->sql + text->start;
	size_t length = text->end - text->start;
	const char *dot = memchr(start, '.', length);

	if (dot && (size_t)(start + length - dot) > 5) {
		str_add(out, start, (size_t)(dot - start) + 4);
		str_puts(out, "'");
	} else {
		str_add(out, start, length);
	}
}

static void emit_escape(Translation *t, int open, int close, Str *out)
{
	const Token *items = t->tokens.items;
	const Token *word = &items[open + 1];
	const char *sql = t->sql;

	if (close <= open + 1) {
		fail(t, "42000", "Malformed escape sequence%.*s", "", 0);
	} else if (token_is(sql, word, "fn")) {
		emit_function(t, open + 2, close, out);
	} else if (token_is(sql, word, "d") || token_is(sql, word, "t") || token_is(sql, word, "ts")) {
		if (close != open + 3 || items[open + 2].kind != T_STRING) {
			fail(t, "42000", "Malformed date or time literal%.*s", "", 0);
		} else {
			emit_literal(t, &items[open + 2], out);
		}
	} else if (token_is(sql, word, "oj")) {
		emit(t, open + 2, close, out);
	} else if (token_is(sql, word, "escape")) {
		str_puts(out, "ESCAPE ");
		emit(t, open + 2, close, out);
	} else if (token_is(sql, word, "call") || token_is(sql, word, "?")) {
		fail(t, "HYC00", "4D has no procedures to call%.*s", "", 0);
	} else {
		fail(t, "HYC00", "Unsupported escape sequence {%.*s}", sql + word->start, word->end - word->start);
	}
}

/* Copies tokens from `from` up to but not including `to`, with the white space
 * and comments between them. */
static void emit(Translation *t, int from, int to, Str *out)
{
	int i;

	for (i = from; i < to && !t->failed; i++) {
		if (t->escapes && token_is(t->sql, &t->tokens.items[i], "{")) {
			int close = closing_brace(t, i);

			if (close < 0 || close >= to) {
				fail(t, "42000", "An escape sequence is not closed%.*s", "", 0);
				return;
			}
			emit_escape(t, i, close, out);
			i = close;
		} else {
			emit_token(t, i, out);
		}
		if (i + 1 < to) {
			str_add(out, t->sql + t->tokens.items[i].end, t->tokens.items[i + 1].start - t->tokens.items[i].end);
		}
	}
}

/* ------------------------------------------------------------------------ */
/* What programs wrap around a query to look at it                          */
/* ------------------------------------------------------------------------ */

static const char *const after_from[] = {"WHERE", "GROUP", "HAVING", "ORDER", "LIMIT", "OFFSET", "FOR", NULL};

static bool read_count(const char *sql, const Token *token, unsigned long *count)
{
	size_t i;

	if (token->kind != T_NUMBER || token->end - token->start > 9) {
		return false;
	}
	for (i = token->start; i < token->end; i++) {
		if (!is_digit(sql[i])) {
			return false;
		}
	}
	*count = strtoul(sql + token->start, NULL, 10);
	return true;
}

char *limit_rows(const char *sql, unsigned long limit)
{
	Tokens t = tokenize(sql);
	Str out = {0};
	int i, at = -1;
	size_t end;
	bool ok = t.count > 0;

	for (i = 0; i < t.count; i++) {
		if (t.items[i].depth == 0 && token_is(sql, &t.items[i], "LIMIT")) {
			at = i;
		}
		if (t.items[i].depth == 0 && token_is(sql, &t.items[i], "FOR")) {
			ok = false; /* FOR UPDATE and LIMIT exclude each other */
		}
	}
	end = ok ? t.items[t.count - 1].end : 0;
	if (ok && at >= 0) {
		unsigned long present = limit;

		ok = at + 1 < t.count && (at_is(sql, &t, at + 1, "ALL") || read_count(sql, &t.items[at + 1], &present) || limit == 0);
		if (ok) {
			str_add(&out, sql, t.items[at + 1].start);
			str_printf(&out, "%lu", present < limit ? present : limit);
			str_add(&out, sql + t.items[at + 1].end, end - t.items[at + 1].end);
		}
	} else if (ok) {
		str_add(&out, sql, end);
		str_printf(&out, " LIMIT %lu", limit);
	}
	free(t.items);
	return out.data;
}

/* "0 = 1" and "1 = 0", maybe in parentheses: a query for the columns only. */
static int skip_false(const char *sql, const Tokens *t, int i)
{
	int open = 0;
	unsigned long a, b;

	while (at_is(sql, t, i, "(")) {
		open++;
		i++;
	}
	if (i + 2 >= t->count || !read_count(sql, &t->items[i], &a) || !token_is(sql, &t->items[i + 1], "=")
			|| !read_count(sql, &t->items[i + 2], &b) || a == b) {
		return -1;
	}
	for (i += 3; open > 0; open--, i++) {
		if (!at_is(sql, t, i, ")")) {
			return -1;
		}
	}
	return i;
}

/* 4D has neither derived tables nor TOP. These forms, and no others, can be
 * written without:
 *   SELECT [TOP n] * FROM (query) [[AS] alias] [WHERE 0 = 1] [LIMIT n]
 *   SELECT [ALL | DISTINCT] TOP n ... */
static char *unwrap_once(const char *sql)
{
	Tokens t = tokenize(sql);
	char *result = NULL, *inner;
	unsigned long limit = 0, n;
	bool limited = false;
	int i = 1, close;

	if (!at_is(sql, &t, 0, "SELECT")) {
		goto done;
	}
	if (at_is(sql, &t, i, "ALL") || at_is(sql, &t, i, "DISTINCT")) {
		i++;
	}
	if (at_is(sql, &t, i, "TOP") && i + 1 < t.count && read_count(sql, &t.items[i + 1], &limit)
			&& !at_is(sql, &t, i + 2, "PERCENT") && !at_is(sql, &t, i + 2, ",") && !at_is(sql, &t, i + 2, "FROM")) {
		Str text = {0};

		str_add(&text, sql, t.items[i].start);
		str_puts(&text, sql + t.items[i + 1].end + strspn(sql + t.items[i + 1].end, " "));
		result = limit_rows(text.data, limit);
		free(text.data);
		goto done;
	}
	if (!(i == 1 && at_is(sql, &t, 1, "*") && at_is(sql, &t, 2, "FROM") && at_is(sql, &t, 3, "(")
			&& at_is(sql, &t, 4, "SELECT"))) {
		goto done;
	}
	for (close = 5; close < t.count && !(t.items[close].depth == 0 && token_is(sql, &t.items[close], ")")); close++) {
	}
	i = close + 1;
	if (at_is(sql, &t, i, "AS")) {
		i++;
	}
	if (i < t.count && (t.items[i].kind == T_NAME || t.items[i].kind == T_QUOTED
			|| (t.items[i].kind == T_WORD && !one_of(sql, &t.items[i], after_from)))) {
		i++;
	}
	if (at_is(sql, &t, i, "WHERE")) {
		i = skip_false(sql, &t, i + 1);
		if (i < 0) {
			goto done;
		}
		limited = true;
	}
	if (at_is(sql, &t, i, "LIMIT") && i + 1 < t.count && read_count(sql, &t.items[i + 1], &n)) {
		limit = limited ? 0 : n;
		limited = true;
		i += 2;
	}
	if (close >= t.count || i != t.count) {
		goto done;
	}
	inner = xstrndup(sql + t.items[4].start, t.items[close].start - t.items[4].start);
	if (limited) {
		result = limit_rows(inner, limit);
		free(inner);
	} else {
		result = inner;
	}
done:
	free(t.items);
	return result;
}

char *translate_sql(const char *sql, bool escapes, bool quotes, const char **state, char error[160])
{
	Translation t = {0};
	Str out = {0};
	int i, end;
	char *simpler;

	t.sql = sql;
	t.tokens = tokenize(sql);
	t.escapes = escapes;
	t.quotes = quotes;
	t.state = state;
	t.error = error;
	str_add(&out, "", 0);
	for (end = 0; end < t.tokens.count && !token_is(sql, &t.tokens.items[end], ";"); end++) {
	}
	for (i = end; i < t.tokens.count; i++) {
		if (!token_is(sql, &t.tokens.items[i], ";")) {
			fail(&t, "HYC00", "4D SQL statements must be executed one at a time%.*s", "", 0);
		}
	}
	if (end == 0) {
		fail(&t, "42000", "The statement is empty%.*s", "", 0);
	}
	emit(&t, 0, end, &out);
	free(t.tokens.items);
	if (t.failed) {
		free(out.data);
		return NULL;
	}
	while ((simpler = unwrap_once(out.data))) {
		free(out.data);
		out.data = simpler;
	}
	return out.data;
}

Marks find_marks(const char *sql)
{
	Tokens t = tokenize(sql);
	Marks marks = {NULL, 0};
	int i;

	marks.offsets = xcalloc((size_t)t.count, sizeof(size_t));
	for (i = 0; i < t.count; i++) {
		if (t.items[i].kind == T_MARK) {
			marks.offsets[marks.count++] = t.items[i].start;
		}
	}
	free(t.items);
	return marks;
}

static bool starts_with(const char *sql, const char *const *words)
{
	Tokens t = tokenize(sql);
	bool found = t.count > 0 && one_of(sql, &t.items[0], words);

	free(t.items);
	return found;
}

bool first_word_is(const char *sql, const char *word)
{
	const char *words[2] = {word, NULL};

	return starts_with(sql, words);
}

bool contains_word(const char *sql, const char *word)
{
	Tokens t = tokenize(sql);
	bool found = false;
	int i;

	for (i = 0; i < t.count; i++) {
		found = found || (t.items[i].depth == 0 && token_is(sql, &t.items[i], word));
	}
	free(t.items);
	return found;
}

bool changes_many_rows(const char *sql)
{
	Tokens t = tokenize(sql);
	bool many = false;
	int i;

	if (t.count && (token_is(sql, &t.items[0], "UPDATE") || token_is(sql, &t.items[0], "DELETE"))) {
		many = true;
	} else if (t.count && token_is(sql, &t.items[0], "INSERT")) {
		for (i = 1; i < t.count; i++) { /* ... SELECT ..., or VALUES (...), (...) */
			many = many || token_is(sql, &t.items[i], "SELECT")
				|| (i > 1 && t.items[i].depth == 0 && token_is(sql, &t.items[i], ",") && token_is(sql, &t.items[i - 1], ")"));
		}
	}
	free(t.items);
	return many;
}

bool is_select(const char *sql)
{
	return first_word_is(sql, "SELECT");
}

bool has_result_set(const char *sql)
{
	static const char *const words[] = {
		"INSERT", "UPDATE", "DELETE", "CREATE", "DROP", "ALTER", "START", "COMMIT", "ROLLBACK", "GRANT", "REVOKE",
		"LOCK", "UNLOCK", "REPLICATE", "SYNCHRONIZE", "SET", "USE", NULL
	};

	return !starts_with(sql, words);
}

/* ------------------------------------------------------------------------ */
/* Which column is which                                                    */
/* ------------------------------------------------------------------------ */

static bool is_name(const Token *token)
{
	return token->kind == T_WORD || token->kind == T_NAME;
}

static char *name_of(const char *sql, const Token *token)
{
	size_t skip = token->kind == T_NAME;

	return xstrndup(sql + token->start + skip, token->end - token->start - 2 * skip);
}

static void read_item(const char *sql, const Token *t, int count, SelectItem *item)
{
	memset(item, 0, sizeof(*item));
	item->start = t[0].start;
	item->end = t[count - 1].end;
	if (count >= 2 && is_name(&t[count - 1]) && !token_is(sql, &t[count - 2], ".")) {
		int before = count - 1 - (token_is(sql, &t[count - 2], "AS") ? 1 : 0);

		/* "a b" is an alias, "CASE ... END" is not */
		if (before < count - 1 || (before > 0 && before <= 3 && is_name(&t[0]) && !token_is(sql, &t[count - 1], "END"))) {
			item->alias = name_of(sql, &t[count - 1]);
			count = before;
		}
	}
	if (count == 1 && is_name(&t[0])) {
		item->column = name_of(sql, &t[0]);
	} else if (count == 3 && is_name(&t[0]) && token_is(sql, &t[1], ".") && is_name(&t[2])) {
		item->table = name_of(sql, &t[0]);
		item->column = name_of(sql, &t[2]);
	}
}

bool parse_select(const char *sql, SelectList *list)
{
	static const char *const not_an_alias[] = {
		"ON", "JOIN", "INNER", "LEFT", "RIGHT", "FULL", "CROSS", "OUTER", "USING", "NATURAL", NULL
	};
	Tokens t = tokenize(sql);
	int i = 1, start, from;
	bool ok = false;

	memset(list, 0, sizeof(*list));
	if (!at_is(sql, &t, 0, "SELECT")) {
		goto done;
	}
	if (at_is(sql, &t, i, "ALL") || at_is(sql, &t, i, "DISTINCT")) {
		i++;
	}
	start = i;
	for (from = i; from < t.count && !(t.items[from].depth == 0 && token_is(sql, &t.items[from], "FROM")); from++) {
	}
	if (from == t.count || from == start) {
		goto done;
	}
	list->list_start = t.items[start].start;
	list->list_end = t.items[from - 1].end;
	list->all = from == start + 1 && at_is(sql, &t, start, "*");
	list->items = xcalloc((size_t)(from - start), sizeof(SelectItem));
	for (i = start; i <= from; i++) {
		if (i == from || (t.items[i].depth == 0 && token_is(sql, &t.items[i], ","))) {
			if (i == start) {
				goto done;
			}
			read_item(sql, &t.items[start], i - start, &list->items[list->item_count++]);
			start = i + 1;
		}
	}
	list->tables = xcalloc((size_t)t.count, sizeof(*list->tables));
	for (i = from; i < t.count; i++) {
		const Token *token = &t.items[i];

		if (token->depth != 0) {
			continue;
		}
		if (i > from && one_of(sql, token, after_from)) {
			break;
		}
		if ((i == from || token_is(sql, token, ",") || token_is(sql, token, "JOIN")) && i + 1 < t.count) {
			if (!is_name(&t.items[i + 1])) {
				goto done;
			}
			list->tables[list->table_count].name = name_of(sql, &t.items[++i]);
			if (at_is(sql, &t, i + 1, "AS")) {
				i++;
			}
			if (i + 1 < t.count && is_name(&t.items[i + 1]) && !one_of(sql, &t.items[i + 1], after_from)
					&& !one_of(sql, &t.items[i + 1], not_an_alias)) {
				list->tables[list->table_count].alias = name_of(sql, &t.items[++i]);
			}
			list->table_count++;
		}
	}
	ok = list->table_count > 0;
done:
	free(t.items);
	if (!ok) {
		free_select(list);
	}
	return ok;
}

void free_select(SelectList *list)
{
	int i;

	for (i = 0; i < list->item_count; i++) {
		free(list->items[i].column);
		free(list->items[i].table);
		free(list->items[i].alias);
	}
	for (i = 0; i < list->table_count; i++) {
		free(list->tables[i].name);
		free(list->tables[i].alias);
	}
	free(list->items);
	free(list->tables);
	memset(list, 0, sizeof(*list));
}
