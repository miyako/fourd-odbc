/*
 * fourd-odbc tests.
 *
 *   test_driver [--live HOST:PORT] [--record HOST:PORT] [--list] [NAME...]
 *
 * Without an option the recordings in tests/recordings are played back, and no
 * 4D is needed. --record writes them anew from tests/fixture/serve.sh.
 *
 * The same source is built three times: linked to the driver itself, to
 * unixODBC and to iODBC (whose wide characters have four bytes).
 *
 * Copyright (c) 2026 Keisuke Miyako
 * SPDX-License-Identifier: MIT
 */
#ifdef _WIN32
# define WIN32_LEAN_AND_MEAN
# include <winsock2.h>
# include <windows.h>
#endif
#include <sql.h>
#include <sqlext.h>
#include <sqlucode.h>

#include <math.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "player.h"

#ifndef SQL_ATTR_CONNECTION_DEAD
# define SQL_ATTR_CONNECTION_DEAD 1209
#endif

#ifdef VIA_IODBC
_Static_assert(sizeof(SQLWCHAR) == 4, "these are not iODBC's headers");
#endif

static int failures, checks;
static const char *live_host;
static int live_port, port;
static enum { REPLAY, RECORD, LIVE } mode = REPLAY;
static SQLHENV env;
static SQLHDBC dbc;
static SQLHSTMT st;

/* ---- text ---- */

#define RING 16
static SQLWCHAR *W(const char *text)
{
	static SQLWCHAR *ring[RING];
	static int at;
	const unsigned char *p = (const unsigned char *)text;
	SQLWCHAR *out;
	size_t n = 0;

	at = (at + 1) % RING;
	free(ring[at]);
	out = ring[at] = calloc(strlen(text) + 1, 2 * sizeof(SQLWCHAR));
	while (*p) {
		uint32_t c = *p++;
		int more = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : c >= 0xC0 ? 1 : 0;

		c = more == 3 ? c & 7 : more == 2 ? c & 15 : more ? c & 31 : c;
		while (more--) {
			c = c << 6 | (*p++ & 63);
		}
		if (sizeof(SQLWCHAR) == 2 && c > 0xFFFF) {
			out[n++] = (SQLWCHAR)(0xD7C0 + (c >> 10));
			c = 0xDC00 + (c & 0x3FF);
		}
		out[n++] = (SQLWCHAR)c;
	}
	return out;
}

static const char *U(const SQLWCHAR *text)
{
	static char *ring[RING];
	static int at;
	size_t n = 0, i;
	char *out;

	for (i = 0; text[i]; i++) {
	}
	at = (at + 1) % RING;
	free(ring[at]);
	out = ring[at] = calloc(i + 1, 4);
	for (i = 0; text[i]; i++) {
		uint32_t c = (uint32_t)text[i];

		if (sizeof(SQLWCHAR) == 2 && c >= 0xD800 && c < 0xDC00 && text[i + 1]) {
			c = 0x10000 + ((c - 0xD800) << 10) + ((uint32_t)text[++i] - 0xDC00);
		}
		if (c < 0x80) {
			out[n++] = (char)c;
		} else if (c < 0x800) {
			out[n++] = (char)(0xC0 | c >> 6);
			out[n++] = (char)(0x80 | (c & 63));
		} else if (c < 0x10000) {
			out[n++] = (char)(0xE0 | c >> 12);
			out[n++] = (char)(0x80 | (c >> 6 & 63));
			out[n++] = (char)(0x80 | (c & 63));
		} else {
			out[n++] = (char)(0xF0 | c >> 18);
			out[n++] = (char)(0x80 | (c >> 12 & 63));
			out[n++] = (char)(0x80 | (c >> 6 & 63));
			out[n++] = (char)(0x80 | (c & 63));
		}
	}
	return out;
}

static size_t length_of(const SQLWCHAR *text)
{
	size_t n = 0;

	while (text[n]) {
		n++;
	}
	return n;
}

/* ---- checks ---- */

static const char *message(SQLSMALLINT type, SQLHANDLE handle)
{
	static char out[2200];
	SQLWCHAR state[6] = {0}, text[1000] = {0};
	SQLINTEGER native = 0;

	if (!SQL_SUCCEEDED(SQLGetDiagRecW(type, handle, 1, state, &native, text, 1000, NULL))) {
		return "-----";
	}
	snprintf(out, sizeof(out), "%s (%d) %s", U(state), (int)native, U(text));
	return out;
}

/* "" if there is none */
static const char *state_of(SQLSMALLINT type, SQLHANDLE handle)
{
	static char out[6];

	snprintf(out, sizeof(out), "%.5s", message(type, handle));
#ifdef VIA_IODBC
	if (strncmp(out, "S1", 2) == 0) { /* iODBC's own errors have the names of ODBC 2 */
		memcpy(out, "HY", 2);
	}
#endif
	return strcmp(out, "-----") == 0 ? "" : out;
}

static void failed(int line, const char *format, ...)
{
	va_list args;

	failures++;
	fprintf(stderr, "  line %d: ", line);
	va_start(args, format);
	vfprintf(stderr, format, args);
	va_end(args);
	fputc('\n', stderr);
}

#define CHECK(x) do { checks++; if (!(x)) { failed(__LINE__, "%s", #x); } } while (0)
#define EQ(a, b) do { long long a_ = (long long)(a), b_ = (long long)(b); checks++; \
	if (a_ != b_) { failed(__LINE__, "%s is %lld, expected %lld", #a, a_, b_); } } while (0)
#define STR(a, b) do { const char *a_ = (a), *b_ = (b); checks++; \
	if (strcmp(a_, b_) != 0) { failed(__LINE__, "%s is \"%.300s\", expected \"%.300s\"", #a, a_, b_); } } while (0)
#define OK_(type, handle, x) do { SQLRETURN r_ = (x); checks++; \
	if (!SQL_SUCCEEDED(r_)) { failed(__LINE__, "%s: %d %s", #x, r_, message(type, handle)); } } while (0)
#define OK(x) OK_(SQL_HANDLE_STMT, st, x)
#define OKD(x) OK_(SQL_HANDLE_DBC, dbc, x)
#define FAILS(state, x) do { SQLRETURN r_ = (x); checks++; \
	if (r_ != SQL_ERROR || strcmp(state_of(SQL_HANDLE_STMT, st), state) != 0) { \
		failed(__LINE__, "%s: %d %s, expected %s", #x, r_, message(SQL_HANDLE_STMT, st), state); } } while (0)
#define WARNS(state, x) do { SQLRETURN r_ = (x); checks++; \
	if (r_ != SQL_SUCCESS_WITH_INFO || strcmp(state_of(SQL_HANDLE_STMT, st), state) != 0) { \
		failed(__LINE__, "%s: %d %s, expected a warning %s", #x, r_, message(SQL_HANDLE_STMT, st), state); } } while (0)

/* ---- connecting ---- */

static SQLRETURN open_dbc(SQLHDBC handle, const char *settings)
{
	char text[2048];
	const char *driver = getenv("FOURD_ODBC_DRIVER"); /* for the driver managers */

	snprintf(text, sizeof(text), "%s%s%sServer=127.0.0.1;Port=%d;UID=Administrator;%s",
		driver ? "Driver=" : "", driver ? driver : "", driver ? ";" : "", port, settings);
	return SQLDriverConnectW(handle, NULL, W(text), SQL_NTS, NULL, 0, NULL, SQL_DRIVER_NOPROMPT);
}

static void begin(void)
{
	SQLAllocHandle(SQL_HANDLE_ENV, SQL_NULL_HANDLE, &env);
	SQLSetEnvAttr(env, SQL_ATTR_ODBC_VERSION, (SQLPOINTER)SQL_OV_ODBC3, 0);
	SQLAllocHandle(SQL_HANDLE_DBC, env, &dbc);
}

static bool open_all(const char *settings)
{
	SQLRETURN rc;

	begin();
	rc = open_dbc(dbc, settings);
	if (!SQL_SUCCEEDED(rc)) {
		failed(__LINE__, "connecting: %s", message(SQL_HANDLE_DBC, dbc));
		return false;
	}
	OKD(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &st));
	return true;
}

static void close_all(void)
{
	OKD(SQLDisconnect(dbc));
	EQ(SQLFreeHandle(SQL_HANDLE_DBC, dbc), SQL_SUCCESS);
	EQ(SQLFreeHandle(SQL_HANDLE_ENV, env), SQL_SUCCESS);
}

static SQLRETURN run(const char *sql)
{
	SQLFreeStmt(st, SQL_CLOSE);
	return SQLExecDirectW(st, W(sql), SQL_NTS);
}

/* A table of its own for each test, without a trace of the last run. */
static void table(const char *name, const char *columns)
{
	char sql[1000];

	snprintf(sql, sizeof(sql), "DROP TABLE IF EXISTS %s", name);
	OK(run(sql));
	snprintf(sql, sizeof(sql), "CREATE TABLE %s (%s)", name, columns);
	OK(run(sql));
}

static const char *get(SQLUSMALLINT column)
{
	static char ring[8][4096];
	static int at;
	SQLWCHAR text[2000];
	SQLLEN length;
	SQLRETURN rc = SQLGetData(st, column, SQL_C_WCHAR, text, sizeof(text), &length);

	at = (at + 1) % 8;
	if (!SQL_SUCCEEDED(rc)) {
		snprintf(ring[at], sizeof(ring[at]), "error %s", message(SQL_HANDLE_STMT, st));
	} else {
		snprintf(ring[at], sizeof(ring[at]), "%s", length == SQL_NULL_DATA ? "NULL" : U(text));
	}
	return ring[at];
}

/* All rows and columns of a query, with "|" and ";". */
static const char *rows(const char *sql)
{
	static char out[20000];
	SQLSMALLINT columns = 0;
	SQLUSMALLINT i;
	SQLRETURN rc = sql ? run(sql) : SQL_SUCCESS;
	size_t n = 0;

	out[0] = '\0';
	if (!SQL_SUCCEEDED(rc)) {
		snprintf(out, sizeof(out), "error %s", message(SQL_HANDLE_STMT, st));
		return out;
	}
	SQLNumResultCols(st, &columns);
	while (SQL_SUCCEEDED(rc = SQLFetch(st))) {
		n += (size_t)snprintf(out + n, sizeof(out) - n, "%s", n ? ";" : "");
		for (i = 1; i <= columns && n < 15000; i++) {
			n += (size_t)snprintf(out + n, sizeof(out) - n, "%s%s", i > 1 ? "|" : "", get(i));
		}
	}
	if (rc != SQL_NO_DATA) {
		snprintf(out + n, sizeof(out) - n, "error %s", message(SQL_HANDLE_STMT, st));
	}
	SQLFreeStmt(st, SQL_CLOSE);
	return out;
}

static void bind_text(SQLUSMALLINT number, const char *text)
{
	OK(SQLBindParameter(st, number, SQL_PARAM_INPUT, SQL_C_CHAR, SQL_VARCHAR, 255, 0, (SQLPOINTER)text, 0, NULL));
}

/* ------------------------------------------------------------------------ */
/* Without a server                                                         */
/* ------------------------------------------------------------------------ */

static const char *native(const char *sql)
{
	static char out[4000];
	SQLWCHAR text[2000] = {0};
	SQLINTEGER length = 0;
	SQLRETURN rc = SQLNativeSqlW(dbc, W(sql), SQL_NTS, text, 2000, &length);

	snprintf(out, sizeof(out), "%s", SQL_SUCCEEDED(rc) ? U(text) : state_of(SQL_HANDLE_DBC, dbc));
	return out;
}

static void test_escapes(void)
{
	SQLWCHAR small[8];
	SQLINTEGER length;

	if (!open_all("")) {
		return;
	}
	STR(native("SELECT 1 FROM t"), "SELECT 1 FROM t");
	STR(native(" SELECT a ; "), "SELECT a");
	STR(native("SELECT a; SELECT b"), "HYC00");
	STR(native("SELECT \"a b\", 'say \"x\"', [c\"d] FROM \"T\" -- \"no\"\nWHERE /* \"no\" */ x = 1"),
		"SELECT [a b], 'say \"x\"', [c\"d] FROM [T] -- \"no\"\nWHERE /* \"no\" */ x = 1");
	STR(native("SELECT \"a\"\"b\" FROM t"), "SELECT [a\"b] FROM t");
	STR(native("SELECT \"a]b\" FROM t"), "42000");
	STR(native("SELECT 'it''s {d}' FROM t"), "SELECT 'it''s {d}' FROM t");
	STR(native("INSERT INTO t VALUES ({d '2024-02-29'}, {t '08:30:00'}, {ts '2024-02-29 08:30:00.123456'})"),
		"INSERT INTO t VALUES ('2024-02-29', '08:30:00', '2024-02-29 08:30:00.123')");
	STR(native("SELECT {fn UCASE({fn LEFT(a, 2)})}, {fn CURRENT_DATE} FROM t"), "SELECT UPPER(LEFT(a, 2)), CURRENT_DATE() FROM t");
	STR(native("SELECT {fn CONVERT(a, SQL_INTEGER)} FROM t"), "SELECT CAST(a AS INT) FROM t");
	STR(native("SELECT {fn SOUNDEX(a)} FROM t"), "HYC00");
	STR(native("SELECT * FROM {oj a LEFT OUTER JOIN b ON a.x = b.x} WHERE a.y LIKE 'x!%' {escape '!'}"),
		"SELECT * FROM a LEFT OUTER JOIN b ON a.x = b.x WHERE a.y LIKE 'x!%' ESCAPE '!'");
	STR(native("{call p(1)}"), "HYC00");
	STR(native("SELECT {d '2024-01-01' FROM t"), "42000");
	/* What BI programs wrap around a query */
	STR(native("SELECT * FROM (SELECT a, b FROM t WHERE c IN (1, 2)) x"), "SELECT a, b FROM t WHERE c IN (1, 2)");
	STR(native("SELECT * FROM (SELECT a FROM t) AS \"x\" WHERE 0 = 1"), "SELECT a FROM t LIMIT 0");
	STR(native("SELECT * FROM (SELECT a FROM t LIMIT 50) x LIMIT 10"), "SELECT a FROM t LIMIT 10");
	STR(native("SELECT * FROM (SELECT a FROM t LIMIT 5) x LIMIT 10"), "SELECT a FROM t LIMIT 5");
	STR(native("SELECT * FROM (SELECT * FROM (SELECT a FROM t) x WHERE (1=0)) y"), "SELECT a FROM t LIMIT 0");
	STR(native("SELECT TOP 10 a FROM t"), "SELECT a FROM t LIMIT 10");
	STR(native("SELECT TOP 0 * FROM (SELECT a FROM t) x"), "SELECT a FROM t LIMIT 0");
	STR(native("SELECT x.a FROM (SELECT a FROM t) x"), "SELECT x.a FROM (SELECT a FROM t) x");
	STR(native("SELECT * FROM (SELECT a FROM t) x WHERE a = 1"), "SELECT * FROM (SELECT a FROM t) x WHERE a = 1");
	EQ(SQLNativeSqlW(dbc, W("SELECT abcdef"), SQL_NTS, small, 8, &length), SQL_SUCCESS_WITH_INFO);
	STR(state_of(SQL_HANDLE_DBC, dbc), "01004");
	STR(U(small), "SELECT ");
	EQ(length, 13);
	close_all();
}

/* A program that passes nonsense gets an error, not a crash. */
static void test_handles(void)
{
#ifndef VIA_MANAGER
	SQLHANDLE junk = &failures, out = NULL;
	SQLHSTMT freed;
	SQLSMALLINT n;
	char zeros[64] = {0};

	if (!open_all("")) {
		return;
	}
	EQ(SQLFetch(junk), SQL_INVALID_HANDLE);
	EQ(SQLFetch(zeros), SQL_INVALID_HANDLE);
	EQ(SQLFetch(NULL), SQL_INVALID_HANDLE);
	EQ(SQLFetch(dbc), SQL_INVALID_HANDLE); /* a handle, but of another kind */
	EQ(SQLExecDirectW((SQLHSTMT)8, W("x"), SQL_NTS), SQL_INVALID_HANDLE);
	EQ(SQLDisconnect(st), SQL_INVALID_HANDLE);
	EQ(SQLAllocHandle(SQL_HANDLE_STMT, junk, &out), SQL_INVALID_HANDLE);
	EQ(SQLAllocHandle(SQL_HANDLE_DBC, dbc, &out), SQL_INVALID_HANDLE);
	EQ(SQLAllocHandle(77, dbc, &out), SQL_ERROR);
	EQ(SQLFreeHandle(SQL_HANDLE_STMT, junk), SQL_INVALID_HANDLE);
	EQ(SQLFreeHandle(77, st), SQL_INVALID_HANDLE);
	EQ(SQLGetDiagRecW(SQL_HANDLE_STMT, junk, 1, NULL, NULL, NULL, 0, NULL), SQL_INVALID_HANDLE);
	EQ(SQLGetDiagRecW(99, st, 1, NULL, NULL, NULL, 0, NULL), SQL_INVALID_HANDLE);
	EQ(SQLCopyDesc(st, junk), SQL_INVALID_HANDLE);
	EQ(SQLEndTran(SQL_HANDLE_STMT, st, SQL_COMMIT), SQL_INVALID_HANDLE);
	OKD(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &freed));
	EQ(SQLFreeHandle(SQL_HANDLE_STMT, freed), SQL_SUCCESS);
	EQ(SQLFreeHandle(SQL_HANDLE_STMT, freed), SQL_INVALID_HANDLE);
	EQ(SQLNumResultCols(freed, &n), SQL_INVALID_HANDLE);
	EQ(SQLFreeHandle(SQL_HANDLE_DBC, dbc), SQL_ERROR); /* still connected */
	STR(state_of(SQL_HANDLE_DBC, dbc), "HY010");
	EQ(SQLFreeHandle(SQL_HANDLE_ENV, env), SQL_ERROR);
	freed = st;
	OKD(SQLDisconnect(dbc)); /* frees the statements */
	EQ(SQLFetch(freed), SQL_INVALID_HANDLE);
	EQ(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &out), SQL_ERROR);
	STR(state_of(SQL_HANDLE_DBC, dbc), "08003");
	EQ(SQLDisconnect(dbc), SQL_ERROR);
	EQ(SQLFreeHandle(SQL_HANDLE_DBC, dbc), SQL_SUCCESS);
	EQ(SQLFreeHandle(SQL_HANDLE_DBC, dbc), SQL_INVALID_HANDLE);
	EQ(SQLFreeHandle(SQL_HANDLE_ENV, env), SQL_SUCCESS);
#endif
}

/* ------------------------------------------------------------------------ */
/* Connection                                                               */
/* ------------------------------------------------------------------------ */

static void test_connect(void)
{
	SQLWCHAR text[600], small[10];
	SQLSMALLINT length;
	SQLUSMALLINT s;
	SQLUINTEGER n;
	SQLINTEGER l;
	SQLUSMALLINT functions[SQL_API_ODBC3_ALL_FUNCTIONS_SIZE];
	SQLRETURN rc;
	char input[700];
	const char *driver = getenv("FOURD_ODBC_DRIVER");

	begin();
	EQ(open_dbc(dbc, "Prot=1;"), SQL_SUCCESS_WITH_INFO);
#ifndef VIA_IODBC /* which loses the text of the warning */
	STR(state_of(SQL_HANDLE_DBC, dbc), "01S00");
#endif
	OKD(SQLDisconnect(dbc));
	EQ(open_dbc(dbc, "SSLMode=perhaps"), SQL_ERROR);
	STR(state_of(SQL_HANDLE_DBC, dbc), "HY024");
	EQ(open_dbc(dbc, "PageSize=0"), SQL_ERROR);
	STR(state_of(SQL_HANDLE_DBC, dbc), "HY024");
	/* UID missing: no window appears */
	snprintf(input, sizeof(input), "%s%s%sServer=127.0.0.1;Port=%d", driver ? "Driver=" : "", driver ? driver : "",
		driver ? ";" : "", port);
	EQ(SQLDriverConnectW(dbc, NULL, W(input), SQL_NTS, NULL, 0, NULL, SQL_DRIVER_COMPLETE), SQL_ERROR);
	STR(state_of(SQL_HANDLE_DBC, dbc), "IM008");
	/* a user that does not exist */
	snprintf(input + strlen(input), 100, ";UID=nobody;PWD={sec}}ret};Database=x");
	EQ(SQLDriverConnectW(dbc, NULL, W(input), SQL_NTS, NULL, 0, NULL, SQL_DRIVER_NOPROMPT), SQL_ERROR);
	STR(state_of(SQL_HANDLE_DBC, dbc), "28000");
	CHECK(!strstr(message(SQL_HANDLE_DBC, dbc), "ret"));
	snprintf(strstr(input, ";UID"), 100, ";uid = Administrator ; PWD={};ReadTimeout=60");
	rc = SQLDriverConnectW(dbc, NULL, W(input), SQL_NTS, text, 600, &length, SQL_DRIVER_COMPLETE);
	OKD(rc);
	CHECK(strstr(U(text), "Server=127.0.0.1;") && strstr(U(text), "UID=Administrator;") && strstr(U(text), "ReadTimeout=60"));
	EQ(length, length_of(text));

	OKD(SQLGetInfoW(dbc, SQL_DBMS_NAME, text, sizeof(text), &length));
	STR(U(text), "4D");
	EQ(length, 2 * sizeof(SQLWCHAR));
	OKD(SQLGetInfoW(dbc, SQL_IDENTIFIER_QUOTE_CHAR, text, sizeof(text), &length));
	STR(U(text), "\"");
	OKD(SQLGetInfoW(dbc, SQL_SERVER_NAME, small, sizeof(small), &length)); /* 9 characters fit exactly */
	STR(U(small), "127.0.0.1");
	EQ(SQLGetInfoW(dbc, SQL_SERVER_NAME, small, 5 * sizeof(SQLWCHAR), &length), SQL_SUCCESS_WITH_INFO);
	STR(U(small), "127.");
	EQ(length, 9 * sizeof(SQLWCHAR));
	OKD(SQLGetInfoW(dbc, SQL_TXN_CAPABLE, &s, sizeof(s), NULL));
	EQ(s, SQL_TC_DML);
	OKD(SQLGetInfoW(dbc, SQL_TXN_ISOLATION_OPTION, &n, sizeof(n), NULL));
	EQ(n, SQL_TXN_READ_COMMITTED);
	OKD(SQLGetInfoW(dbc, SQL_GETDATA_EXTENSIONS, &n, sizeof(n), NULL));
	EQ(n, SQL_GD_ANY_COLUMN | SQL_GD_ANY_ORDER | SQL_GD_BOUND);
	OKD(SQLGetFunctions(dbc, SQL_API_ODBC3_ALL_FUNCTIONS, functions));
	CHECK(SQL_FUNC_EXISTS(functions, SQL_API_SQLFETCH));
	CHECK(!SQL_FUNC_EXISTS(functions, SQL_API_SQLBULKOPERATIONS));
	OKD(SQLGetFunctions(dbc, SQL_API_SQLDESCRIBEPARAM, &s));
	EQ(s, SQL_FALSE);
	OKD(SQLGetConnectAttrW(dbc, SQL_ATTR_AUTOCOMMIT, &n, 0, &l));
	EQ(n, SQL_AUTOCOMMIT_ON);
	OKD(SQLGetConnectAttrW(dbc, SQL_ATTR_CONNECTION_DEAD, &n, 0, &l));
	EQ(n, SQL_CD_FALSE);
	EQ(SQLSetConnectAttrW(dbc, SQL_ATTR_TXN_ISOLATION, (SQLPOINTER)SQL_TXN_SERIALIZABLE, 0), SQL_ERROR);
	STR(state_of(SQL_HANDLE_DBC, dbc), "HYC00");
	EQ(open_dbc(dbc, ""), SQL_ERROR);
	STR(state_of(SQL_HANDLE_DBC, dbc), "08002");
	OKD(SQLDisconnect(dbc));
	SQLFreeHandle(SQL_HANDLE_DBC, dbc);
	SQLFreeHandle(SQL_HANDLE_ENV, env);
}

/* ------------------------------------------------------------------------ */
/* Types                                                                    */
/* ------------------------------------------------------------------------ */

#define TYPES "id INT32, b BOOLEAN, s INT16, l INT32, q INT64, r REAL, d TIMESTAMP, t INTERVAL, v VARCHAR(20), x CLOB, y BLOB, u UUID"
#define SMILE "Grüße 😀 日本"

static void fill_types(const char *name)
{
	char sql[600];
	SQLCHAR bit = 1;
	SQLSMALLINT s = -32768;
	SQLINTEGER l = INT32_MAX;
	SQLBIGINT q = INT64_MIN + 1;
	double r = 0.1;
	SQL_DATE_STRUCT d = {2024, 2, 29};
	SQL_TIME_STRUCT t = {8, 30, 5};
	SQLLEN nts = SQL_NTS, five = 5;

	table(name, TYPES);
	snprintf(sql, sizeof(sql), "INSERT INTO %s VALUES (1, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, '0123456789abcdef0123456789ABCDEF')", name);
	OK(SQLBindParameter(st, 1, SQL_PARAM_INPUT, SQL_C_BIT, SQL_BIT, 1, 0, &bit, 0, NULL));
	OK(SQLBindParameter(st, 2, SQL_PARAM_INPUT, SQL_C_SSHORT, SQL_SMALLINT, 0, 0, &s, 0, NULL));
	OK(SQLBindParameter(st, 3, SQL_PARAM_INPUT, SQL_C_SLONG, SQL_INTEGER, 0, 0, &l, 0, NULL));
	OK(SQLBindParameter(st, 4, SQL_PARAM_INPUT, SQL_C_SBIGINT, SQL_BIGINT, 0, 0, &q, 0, NULL));
	OK(SQLBindParameter(st, 5, SQL_PARAM_INPUT, SQL_C_DOUBLE, SQL_DOUBLE, 0, 0, &r, 0, NULL));
	OK(SQLBindParameter(st, 6, SQL_PARAM_INPUT, SQL_C_TYPE_DATE, SQL_TYPE_DATE, 10, 0, &d, 0, NULL));
	OK(SQLBindParameter(st, 7, SQL_PARAM_INPUT, SQL_C_TYPE_TIME, SQL_TYPE_TIME, 8, 0, &t, 0, NULL));
	OK(SQLBindParameter(st, 8, SQL_PARAM_INPUT, SQL_C_WCHAR, SQL_WVARCHAR, 20, 0, W(SMILE), 0, &nts));
	OK(SQLBindParameter(st, 9, SQL_PARAM_INPUT, SQL_C_CHAR, SQL_LONGVARCHAR, 100, 0, "line 1\nline 2 " SMILE, 0, &nts));
	OK(SQLBindParameter(st, 10, SQL_PARAM_INPUT, SQL_C_BINARY, SQL_LONGVARBINARY, 5, 0, "\0\1\377ab", 5, &five));
	OK(run(sql));
	SQLFreeStmt(st, SQL_RESET_PARAMS);
	snprintf(sql, sizeof(sql), "INSERT INTO %s (id) VALUES (2)", name);
	OK(run(sql));
	snprintf(sql, sizeof(sql), "INSERT INTO %s (id, b, s, l, q, r, v, x) VALUES (3, 0, 0, 0, 0, 0, '', '')", name);
	OK(run(sql));
}

static void test_types(void)
{
	static const struct {
		const char *name;
		SQLSMALLINT type;
		SQLULEN size;
		SQLSMALLINT digits;
	} expected[] = {
		{"id", SQL_INTEGER, 10, 0}, {"b", SQL_BIT, 1, 0}, {"s", SQL_SMALLINT, 5, 0}, {"l", SQL_INTEGER, 10, 0},
		{"q", SQL_BIGINT, 19, 0}, {"r", SQL_DOUBLE, 53, 0}, {"d", SQL_TYPE_DATE, 10, 0}, {"t", SQL_TYPE_TIME, 12, 3},
		{"v", SQL_WVARCHAR, 20, 0}, {"x", SQL_WLONGVARCHAR, 1073741823, 0}, {"y", SQL_LONGVARBINARY, 2147483647, 0},
		{"u", SQL_WVARCHAR, 32, 0},
	};
	SQLWCHAR name[50];
	SQLSMALLINT length, type, digits, nullable, count;
	SQLULEN size;
	SQLUSMALLINT i;
	SQLLEN n = 0, ind[12];
	SQLCHAR bit = 9;
	SQLSMALLINT s = 0;
	SQLINTEGER l = 0;
	SQLBIGINT q = 0;
	double r = 0;
	SQL_DATE_STRUCT d = {0, 0, 0};
	SQL_TIME_STRUCT t = {0, 0, 0};
	SQL_TIMESTAMP_STRUCT ts;
	SQLGUID guid;
	SQLWCHAR v[30], x[60];
	unsigned char y[10];

	if (!open_all("")) {
		return;
	}
	fill_types("odbc_types");
	OK(run("SELECT * FROM odbc_types ORDER BY id"));
	OK(SQLNumResultCols(st, &count));
	EQ(count, 12);
	OK(SQLRowCount(st, &n));
	EQ(n, 3);
	for (i = 0; i < 12; i++) {
		OK(SQLDescribeColW(st, i + 1, name, 50, &length, &type, &size, &digits, &nullable));
		STR(U(name), expected[i].name);
		EQ(length, strlen(expected[i].name));
		EQ(type, expected[i].type);
		EQ(size, expected[i].size);
		EQ(digits, expected[i].digits);
	}
	OK(SQLColAttributeW(st, 9, SQL_DESC_OCTET_LENGTH, NULL, 0, NULL, &n));
	EQ(n, 40);
	OK(SQLColAttributeW(st, 9, SQL_DESC_BASE_COLUMN_NAME, name, sizeof(name), &length, NULL));
	STR(U(name), "v");
	OK(SQLColAttributeW(st, 9, SQL_DESC_BASE_TABLE_NAME, name, sizeof(name), &length, NULL));
	STR(U(name), "odbc_types");
	OK(SQLColAttributeW(st, 4, SQL_DESC_TYPE_NAME, name, sizeof(name), &length, NULL));
	STR(U(name), "INT");
	OK(SQLColAttributeW(st, 7, SQL_DESC_TYPE, NULL, 0, NULL, &n));
	EQ(n, SQL_DATETIME);
	OK(SQLColAttributeW(st, 7, SQL_DESC_CONCISE_TYPE, NULL, 0, NULL, &n));
	EQ(n, SQL_TYPE_DATE);
	FAILS("07009", SQLDescribeColW(st, 13, name, 50, &length, &type, &size, &digits, &nullable));

	OK(SQLBindCol(st, 2, SQL_C_DEFAULT, &bit, 0, &ind[1]));
	OK(SQLBindCol(st, 3, SQL_C_DEFAULT, &s, 0, &ind[2]));
	OK(SQLBindCol(st, 4, SQL_C_DEFAULT, &l, 0, &ind[3]));
	OK(SQLBindCol(st, 5, SQL_C_DEFAULT, &q, 0, &ind[4]));
	OK(SQLBindCol(st, 6, SQL_C_DEFAULT, &r, 0, &ind[5]));
	OK(SQLBindCol(st, 7, SQL_C_DEFAULT, &d, 0, &ind[6]));
	OK(SQLBindCol(st, 8, SQL_C_DEFAULT, &t, 0, &ind[7]));
	OK(SQLBindCol(st, 9, SQL_C_DEFAULT, v, sizeof(v), &ind[8]));
	OK(SQLBindCol(st, 10, SQL_C_DEFAULT, x, sizeof(x), &ind[9]));
	OK(SQLBindCol(st, 11, SQL_C_DEFAULT, y, sizeof(y), &ind[10]));
	OK(SQLFetch(st));
	EQ(bit, 1);
	EQ(s, -32768);
	EQ(l, INT32_MAX);
	EQ(q, INT64_MIN + 1);
	CHECK(r == 0.1);
	CHECK(d.year == 2024 && d.month == 2 && d.day == 29);
	CHECK(t.hour == 8 && t.minute == 30 && t.second == 5);
	STR(U(v), SMILE);
	EQ(ind[8], length_of(v) * sizeof(SQLWCHAR));
	STR(U(x), "line 1\nline 2 " SMILE);
	EQ(ind[10], 5);
	CHECK(memcmp(y, "\0\1\377ab", 5) == 0);
	/* the same row again, as text and as other things */
	STR(get(2), "1");
	STR(get(3), "-32768");
	STR(get(5), "-9223372036854775807");
	STR(get(6), "0.1");
	STR(get(7), "2024-02-29");
	STR(get(8), "08:30:05");
	STR(get(11), "0001FF6162");
	STR(get(12), "0123456789ABCDEF0123456789ABCDEF");
	STR(get(1), "1");
	OK(SQLGetData(st, 12, SQL_C_GUID, &guid, sizeof(guid), &n));
	EQ(guid.Data1, 0x01234567);
	EQ(guid.Data4[7], 0xEF);
	OK(SQLGetData(st, 7, SQL_C_TYPE_TIMESTAMP, &ts, sizeof(ts), &n));
	CHECK(ts.year == 2024 && ts.day == 29 && ts.hour == 0 && ts.fraction == 0);
	/* NULLs */
	OK(SQLFetch(st));
	for (i = 1; i <= 10; i++) {
		EQ(ind[i], SQL_NULL_DATA);
	}
	/* zero and empty are not NULL */
	OK(SQLFetch(st));
	EQ(ind[1], 1);
	EQ(bit, 0);
	EQ(ind[8], 0);
	EQ(v[0], 0);
	CHECK(r == 0);
	EQ(ind[6], SQL_NULL_DATA);
	EQ(SQLFetch(st), SQL_NO_DATA);
	EQ(SQLFetch(st), SQL_NO_DATA);
	OK(SQLCloseCursor(st));
	SQLFreeStmt(st, SQL_UNBIND);

	/* What the fixture put there: a picture and an object, which SQL cannot write */
	OK(run("SELECT photo, extra, CAST(extra AS CLOB) AS json FROM Types WHERE ID = 1"));
	OK(SQLDescribeColW(st, 2, name, 50, &length, &type, &size, &digits, &nullable));
	EQ(type, SQL_LONGVARBINARY);
	OK(SQLFetch(st));
	EQ(SQLGetData(st, 1, SQL_C_BINARY, y, 8, &n), SQL_SUCCESS_WITH_INFO);
	CHECK(memcmp(y, "\x89PNG", 4) == 0);
	CHECK(n > 8);
	CHECK(strstr(get(3), "\"rank\""));
	OK(run("DROP TABLE odbc_types"));
	close_all();
}

static void test_objects(void)
{
	SQLSMALLINT type;

	if (!open_all("ObjectsAsJSON=1;")) {
		return;
	}
	OK(run("SELECT * FROM Types WHERE ID = 1"));
	OK(SQLDescribeColW(st, 13, NULL, 0, NULL, &type, NULL, NULL, NULL));
	EQ(type, SQL_WLONGVARCHAR);
	OK(SQLFetch(st));
	CHECK(strstr(get(13), "\"seed\"") != NULL);
	STR(get(9), "seed");
	OK(SQLBindParameter(st, 1, SQL_PARAM_INPUT, SQL_C_CHAR, SQL_VARCHAR, 10, 0, "seed", 0, NULL));
	OK(run("SELECT t.extra AS \"the object\", t.ID FROM Types t WHERE t.label = ?"));
	SQLFreeStmt(st, SQL_RESET_PARAMS);
	OK(SQLFetch(st));
	CHECK(strstr(get(1), "\"seed\"") != NULL);
	STR(get(2), "1");
	SQLFreeStmt(st, SQL_CLOSE);
	OK(SQLPrepareW(st, W("SELECT extra FROM Types"), SQL_NTS));
	OK(SQLDescribeColW(st, 1, NULL, 0, NULL, &type, NULL, NULL, NULL));
	EQ(type, SQL_WLONGVARCHAR);
	OK(SQLExecute(st));
	OK(SQLFetch(st));
	CHECK(strstr(get(1), "\"seed\"") != NULL);
	close_all();
}

/* ------------------------------------------------------------------------ */
/* Conversions                                                              */
/* ------------------------------------------------------------------------ */

static SQLRETURN get_as(SQLUSMALLINT column, SQLSMALLINT type, void *target, SQLLEN size)
{
	SQLLEN n;

	return SQLGetData(st, column, type, target, size, &n);
}

static void test_conversions(void)
{
	union { signed char c; unsigned char uc; short s; unsigned short us; int l; unsigned int ul; long long q;
		unsigned long long uq; float f; double r; SQL_DATE_STRUCT d; SQL_TIME_STRUCT t; SQL_TIMESTAMP_STRUCT ts;
		SQL_NUMERIC_STRUCT n; char text[200]; SQLGUID g; } v;
	SQLLEN n;
	SQLHDESC ard;
	int i;

	if (!open_all("")) {
		return;
	}
	table("odbc_conv", "l INT32, r REAL, v VARCHAR(40), d TIMESTAMP, t INTERVAL, t2 INTERVAL, b BLOB, q INT64, w VARCHAR(40), bo BOOLEAN");
	{
		SQLBIGINT late = 3000000000;
		SQL_TIMESTAMP_STRUCT ts = {2024, 12, 31, 23, 59, 58, 120000000};

		OK(SQLBindParameter(st, 1, SQL_PARAM_INPUT, SQL_C_CHAR, SQL_TYPE_TIME, 0, 0, "123:04:05.6", 0, NULL));
		OK(SQLBindParameter(st, 2, SQL_PARAM_INPUT, SQL_C_CHAR, SQL_TYPE_TIME, 0, 0, "-00:00:01", 0, NULL));
		OK(SQLBindParameter(st, 3, SQL_PARAM_INPUT, SQL_C_CHAR, SQL_LONGVARBINARY, 0, 0, "0aFF", 0, NULL));
		OK(SQLBindParameter(st, 4, SQL_PARAM_INPUT, SQL_C_SBIGINT, SQL_BIGINT, 0, 0, &late, 0, NULL));
		OK(SQLBindParameter(st, 5, SQL_PARAM_INPUT, SQL_C_TYPE_TIMESTAMP, SQL_TYPE_TIMESTAMP, 23, 3, &ts, 0, NULL));
		OK(run("INSERT INTO odbc_conv (l, r, v, t, t2, b, q, d, w, bo) VALUES (300, -2.75, ' 42 ', ?, ?, ?, ?, ?, '2023-01-31 07:08:09', 1)"));
		SQLFreeStmt(st, SQL_RESET_PARAMS);
	}
	OK(run("SELECT l, r, v, d, t, t2, b, q, w, bo FROM odbc_conv"));
	OK(SQLFetch(st));
	/* 300 */
	FAILS("22003", get_as(1, SQL_C_STINYINT, &v, 0));
	FAILS("22003", get_as(1, SQL_C_UTINYINT, &v, 0));
	FAILS("22003", get_as(1, SQL_C_BIT, &v, 0));
	OK(get_as(1, SQL_C_SSHORT, &v, 0)); EQ(v.s, 300);
	OK(get_as(1, SQL_C_USHORT, &v, 0)); EQ(v.us, 300);
	OK(get_as(1, SQL_C_ULONG, &v, 0)); EQ(v.ul, 300);
	OK(get_as(1, SQL_C_UBIGINT, &v, 0)); EQ(v.uq, 300);
	OK(get_as(1, SQL_C_FLOAT, &v, 0)); CHECK(v.f == 300);
	OK(get_as(1, SQL_C_DOUBLE, &v, 0)); CHECK(v.r == 300);
	OK(get_as(1, SQL_C_CHAR, &v, sizeof(v))); STR(v.text, "300");
	FAILS("07006", get_as(1, SQL_C_TYPE_DATE, &v, 0));
	FAILS("07006", get_as(1, SQL_C_GUID, &v, 0));
	OK(SQLGetData(st, 1, SQL_C_BINARY, &v, sizeof(v), &n)); EQ(n, 4); EQ(v.l, 300);
	/* -2.75 */
	WARNS("01S07", get_as(2, SQL_C_SLONG, &v, 0)); EQ(v.l, -2);
	FAILS("22003", get_as(2, SQL_C_ULONG, &v, 0));
	OK(get_as(2, SQL_C_CHAR, &v, sizeof(v))); STR(v.text, "-2.75");
	OK(SQLGetStmtAttrW(st, SQL_ATTR_APP_ROW_DESC, &ard, 0, NULL));
	/* the documented way to a NUMERIC with a scale: through the descriptor */
	OK_(SQL_HANDLE_DESC, ard, SQLSetDescFieldW(ard, 2, SQL_DESC_TYPE, (SQLPOINTER)SQL_C_NUMERIC, 0));
	OK_(SQL_HANDLE_DESC, ard, SQLSetDescFieldW(ard, 2, SQL_DESC_PRECISION, (SQLPOINTER)10, 0));
	OK_(SQL_HANDLE_DESC, ard, SQLSetDescFieldW(ard, 2, SQL_DESC_SCALE, (SQLPOINTER)3, 0));
#ifdef VIA_IODBC /* knows no SQL_ARD_TYPE */
#else
	OK(get_as(2, SQL_ARD_TYPE, &v, sizeof(v)));
	CHECK(v.n.sign == 0 && v.n.scale == 3 && v.n.precision == 10 && v.n.val[0] == (2750 & 255) && v.n.val[1] == 2750 >> 8 && v.n.val[2] == 0);
#endif
	/* ' 42 ' */
	OK(get_as(3, SQL_C_SLONG, &v, 0)); EQ(v.l, 42);
	OK(get_as(3, SQL_C_DOUBLE, &v, 0)); CHECK(v.r == 42);
	FAILS("22018", get_as(3, SQL_C_TYPE_DATE, &v, 0));
	FAILS("22018", get_as(3, SQL_C_GUID, &v, 0));
	/* 2024-12-31 23:59:58.12 */
	WARNS("01S07", get_as(4, SQL_C_TYPE_DATE, &v, 0)); EQ(v.d.day, 31);
	WARNS("01S07", get_as(4, SQL_C_TYPE_TIME, &v, 0)); EQ(v.t.second, 58);
	OK(get_as(4, SQL_C_TYPE_TIMESTAMP, &v, 0)); EQ(v.ts.hour, 23); EQ(v.ts.fraction, 120000000);
	OK(get_as(4, SQL_C_CHAR, &v, sizeof(v))); STR(v.text, "2024-12-31 23:59:58.120");
	FAILS("07006", get_as(4, SQL_C_SLONG, &v, 0));
	/* 123:04:05.6 and -00:00:01: hours of a 4D Time that no ODBC struct can hold */
	FAILS("22003", get_as(5, SQL_C_TYPE_TIME, &v, 0));
	OK(get_as(5, SQL_C_CHAR, &v, sizeof(v))); STR(v.text, "123:04:05.600");
	FAILS("22003", get_as(6, SQL_C_TYPE_TIME, &v, 0));
	OK(get_as(6, SQL_C_CHAR, &v, sizeof(v))); STR(v.text, "-00:00:01");
	/* 0x0AFF */
	OK(SQLGetData(st, 7, SQL_C_BINARY, &v, sizeof(v), &n)); EQ(n, 2);
	STR(get(7), "0AFF");
	FAILS("07006", get_as(7, SQL_C_SLONG, &v, 0));
	/* 3000000000 */
	FAILS("22003", get_as(8, SQL_C_SLONG, &v, 0));
	OK(get_as(8, SQL_C_ULONG, &v, 0)); CHECK(v.ul == 3000000000u);
	/* text with a date and time */
	OK(get_as(9, SQL_C_TYPE_TIMESTAMP, &v, 0)); EQ(v.ts.minute, 8);
	WARNS("01S07", get_as(9, SQL_C_TYPE_DATE, &v, 0)); EQ(v.d.month, 1);
	FAILS("22018", get_as(9, SQL_C_SLONG, &v, 0));
	OK(get_as(10, SQL_C_CHAR, &v, sizeof(v))); STR(v.text, "1");
	OK(get_as(10, SQL_C_SLONG, &v, 0)); EQ(v.l, 1);
	FAILS("07009", get_as(11, SQL_C_CHAR, &v, 10));
#ifndef VIA_MANAGER
	FAILS("HY003", get_as(1, 1234, &v, 10));
#endif
	/* a NULL without an indicator */
	OK(run("INSERT INTO odbc_conv (l) VALUES (301)"));
	OK(run("SELECT v FROM odbc_conv WHERE l = 301"));
	OK(SQLFetch(st));
	FAILS("22002", SQLGetData(st, 1, SQL_C_CHAR, &v, 10, NULL));
	OK(run("DELETE FROM odbc_conv"));

	/* Into the database: every C type to the column that suits it */
	{
		static const struct { SQLSMALLINT c, sql; const char *column, *expected; } cases[] = {
			{SQL_C_STINYINT, SQL_TINYINT, "l", "-7"}, {SQL_C_UTINYINT, SQL_SMALLINT, "l", "249"},
			{SQL_C_SSHORT, SQL_INTEGER, "q", "-7"}, {SQL_C_USHORT, SQL_INTEGER, "q", "65529"},
			{SQL_C_SLONG, SQL_DOUBLE, "r", "-7"}, {SQL_C_ULONG, SQL_BIGINT, "q", "4294967289"},
			{SQL_C_SBIGINT, SQL_VARCHAR, "v", "-7"}, {SQL_C_SBIGINT, SQL_DECIMAL, "q", "-7"},
			{SQL_C_SLONG, SQL_NUMERIC, "r", "-7"},
		};
		char sql[200];

		for (i = 0; i < (int)(sizeof(cases) / sizeof(cases[0])); i++) {
			v.q = -7;
			OK(SQLBindParameter(st, 1, SQL_PARAM_INPUT, cases[i].c, cases[i].sql, 10, 0, &v, 0, NULL));
			snprintf(sql, sizeof(sql), "INSERT INTO odbc_conv (%s) VALUES (?)", cases[i].column);
			OK(run(sql));
			SQLFreeStmt(st, SQL_RESET_PARAMS);
			snprintf(sql, sizeof(sql), "SELECT %s FROM odbc_conv", cases[i].column);
			STR(rows(sql), cases[i].expected);
			OK(run("DELETE FROM odbc_conv"));
		}
	}
	v.f = 0.1f;
	OK(SQLBindParameter(st, 1, SQL_PARAM_INPUT, SQL_C_FLOAT, SQL_REAL, 0, 0, &v, 0, NULL));
	OK(run("INSERT INTO odbc_conv (l, r) VALUES (1, ?)"));
	memset(&v.n, 0, sizeof(v.n));
	v.n.precision = 9;
	v.n.scale = 2;
	v.n.val[0] = 12345 & 255;
	v.n.val[1] = 12345 >> 8;
	OK(SQLBindParameter(st, 1, SQL_PARAM_INPUT, SQL_C_NUMERIC, SQL_NUMERIC, 9, 2, &v, 0, NULL));
	OK(run("INSERT INTO odbc_conv (l, r) VALUES (2, ?)"));
	OK(SQLBindParameter(st, 1, SQL_PARAM_INPUT, SQL_C_CHAR, SQL_DECIMAL, 9, 2, "9007199254740993", 0, NULL));
	OK(run("INSERT INTO odbc_conv (l, q) VALUES (3, ?)"));
	v.g.Data1 = 0x01020304; v.g.Data2 = 0x0506; v.g.Data3 = 0x0708;
	memcpy(v.g.Data4, "\x09\x0A\x0B\x0C\x0D\x0E\x0F\x10", 8);
	OK(SQLBindParameter(st, 1, SQL_PARAM_INPUT, SQL_C_GUID, SQL_GUID, 16, 0, &v, 0, NULL));
	OK(run("INSERT INTO odbc_conv (l, v) VALUES (4, ?)"));
	SQLFreeStmt(st, SQL_RESET_PARAMS);
	STR(rows("SELECT r, q, v FROM odbc_conv ORDER BY l"), "0.1|NULL|NULL;-123.45|NULL|NULL;NULL|9007199254740993|NULL;NULL|NULL|0102030405060708090A0B0C0D0E0F10");
	/* and what cannot be */
	{
		static const struct { const char *text; SQLSMALLINT type; const char *state; } bad[] = {
			{"abc", SQL_INTEGER, "22018"}, {"", SQL_INTEGER, "22018"}, {"99999999999", SQL_INTEGER, "22003"},
			{"1.5", SQL_INTEGER, "22001"}, {"0x10", SQL_INTEGER, "22018"}, {"2", SQL_BIT, "22003"},
			{"2023-02-29", SQL_TYPE_DATE, "22018"}, {"2023-02-28 10:00:00", SQL_TYPE_DATE, "22008"},
			{"25:61", SQL_TYPE_TIME, "22018"}, {"xyz", SQL_BINARY, "22018"}, {"12", SQL_GUID, "22018"},
			{"\xFF\xFE", SQL_VARCHAR, "22018"},
		};

		for (i = 0; i < (int)(sizeof(bad) / sizeof(bad[0])); i++) {
			SQLFreeStmt(st, SQL_CLOSE);
			OK(SQLBindParameter(st, 1, SQL_PARAM_INPUT, SQL_C_CHAR, bad[i].type, 10, 0, (SQLPOINTER)bad[i].text, 0, NULL));
			FAILS(bad[i].state, SQLExecDirectW(st, W("SELECT l FROM odbc_conv WHERE l = ?"), SQL_NTS));
		}
	}
	SQLFreeStmt(st, SQL_RESET_PARAMS);
	OK(run("DROP TABLE odbc_conv"));
	close_all();
}

/* ------------------------------------------------------------------------ */
/* Parameters                                                               */
/* ------------------------------------------------------------------------ */

static void test_parameters(void)
{
	SQLSMALLINT n;
	SQLLEN count, null = SQL_NULL_DATA, two = 2;
	SQLINTEGER id = 5;
	SQLHSTMT other;

	if (!open_all("")) {
		return;
	}
	table("odbc_par", "id INT32, v VARCHAR(40), d TIMESTAMP, t INTERVAL, b BOOLEAN, r REAL");
	OK(SQLPrepareW(st, W("INSERT INTO odbc_par (id, v, d) VALUES (?, 'what?', ?) -- ?"), SQL_NTS));
	OK(SQLNumParams(st, &n));
	EQ(n, 2);
	OK(SQLNumResultCols(st, &n));
	EQ(n, 0);
	FAILS("07002", SQLExecute(st));
	OK(SQLBindParameter(st, 1, SQL_PARAM_INPUT, SQL_C_SLONG, SQL_INTEGER, 0, 0, &id, 0, NULL));
	OK(SQLBindParameter(st, 2, SQL_PARAM_INPUT, SQL_C_CHAR, SQL_TYPE_DATE, 10, 0, "2024-02-29", 0, NULL));
	for (id = 1; id <= 3; id++) {
		OK(SQLExecute(st));
		OK(SQLRowCount(st, &count));
		EQ(count, 1);
	}
	OK(SQLBindParameter(st, 2, SQL_PARAM_INPUT, SQL_C_CHAR, SQL_TYPE_DATE, 10, 0, NULL, 0, &null));
	OK(SQLExecute(st));
	SQLFreeStmt(st, SQL_RESET_PARAMS);
	STR(rows("SELECT id, v, d FROM odbc_par ORDER BY id"),
		"1|what?|2024-02-29;2|what?|2024-02-29;3|what?|2024-02-29;4|what?|NULL");
	/* a length instead of a terminator */
	OK(SQLBindParameter(st, 1, SQL_PARAM_INPUT, SQL_C_CHAR, SQL_VARCHAR, 10, 0, "abcdef", 0, &two));
	OK(run("UPDATE odbc_par SET v = ? WHERE id = 1"));
	SQLFreeStmt(st, SQL_RESET_PARAMS);
	STR(rows("SELECT v FROM odbc_par WHERE id = 1"), "ab");
	/* A program that sends everything as text; 4D does not convert by itself */
	bind_text(1, "2");
	STR(rows("SELECT id FROM odbc_par WHERE id = ?"), "2");
	bind_text(1, "-1.5");
	OK(run("UPDATE odbc_par SET r = ? WHERE id = 1"));
	bind_text(1, "007");
	FAILS("HY004", run("SELECT id FROM odbc_par WHERE id = ?")); /* surely not a number */
	bind_text(1, "ab");
	STR(rows("SELECT r FROM odbc_par WHERE v = ?"), "-1.5");
	/* dates, times and booleans in conditions */
	OK(SQLBindParameter(st, 1, SQL_PARAM_INPUT, SQL_C_CHAR, SQL_TYPE_DATE, 10, 0, "2024-02-29", 0, NULL));
	STR(rows("SELECT id FROM odbc_par WHERE d = ? ORDER BY id"), "1;2;3");
	OK(SQLBindParameter(st, 1, SQL_PARAM_INPUT, SQL_C_CHAR, SQL_TYPE_TIME, 10, 0, "100:00:00", 0, NULL));
	OK(run("UPDATE odbc_par SET t = ?, b = TRUE WHERE id = 2"));
	STR(rows("SELECT id FROM odbc_par WHERE t = ?"), "2");
	id = 1;
	OK(SQLBindParameter(st, 1, SQL_PARAM_INPUT, SQL_C_SLONG, SQL_BIT, 1, 0, &id, 0, NULL));
	STR(rows("SELECT id FROM odbc_par WHERE b = ?"), "2");
	/* NULL is not equal to anything, and 4D does not even let one ask */
	OK(SQLBindParameter(st, 1, SQL_PARAM_INPUT, SQL_C_CHAR, SQL_VARCHAR, 10, 0, NULL, 0, &null));
	FAILS("42000", run("SELECT id FROM odbc_par WHERE v = ?"));
	/* nothing changed */
	SQLFreeStmt(st, SQL_RESET_PARAMS);
	EQ(run("DELETE FROM odbc_par WHERE id = 99"), SQL_NO_DATA);
	FAILS("HYC00", SQLBindParameter(st, 1, SQL_PARAM_OUTPUT, SQL_C_SLONG, SQL_INTEGER, 0, 0, &id, 0, NULL));
	/* a second statement at the same time */
	OK(run("SELECT id FROM odbc_par ORDER BY id"));
	OK(SQLFetch(st));
	OKD(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &other));
	OK_(SQL_HANDLE_STMT, other, SQLExecDirectW(other, W("SELECT v FROM odbc_par ORDER BY id"), SQL_NTS));
	OK_(SQL_HANDLE_STMT, other, SQLFetch(other));
	OK(SQLFetch(st));
	STR(get(1), "2");
	OK_(SQL_HANDLE_STMT, other, SQLFreeHandle(SQL_HANDLE_STMT, other));
	OK(SQLFetch(st));
	STR(get(1), "3");
	FAILS("24000", SQLExecDirectW(st, W("SELECT id FROM odbc_par"), SQL_NTS));
	OK(run("DROP TABLE odbc_par"));
	close_all();
}

/* Values that are sent after SQLExecute, in pieces */
static void test_late_data(void)
{
	SQLLEN late = SQL_LEN_DATA_AT_EXEC(100), at_exec = SQL_DATA_AT_EXEC, n;
	SQLPOINTER token;
	SQLWCHAR *wide = W("ßtück");
	char buffer[20];

	if (!open_all("")) {
		return;
	}
	table("odbc_late", "x CLOB, y BLOB, w CLOB, id INT32 AUTO_INCREMENT");
	OK(SQLPrepareW(st, W("INSERT INTO odbc_late (x, y, w) VALUES (?, ?, ?)"), SQL_NTS));
	OK(SQLBindParameter(st, 1, SQL_PARAM_INPUT, SQL_C_CHAR, SQL_LONGVARCHAR, 100, 0, (SQLPOINTER)11, 0, &late));
	OK(SQLBindParameter(st, 2, SQL_PARAM_INPUT, SQL_C_BINARY, SQL_LONGVARBINARY, 100, 0, (SQLPOINTER)22, 0, &at_exec));
	OK(SQLBindParameter(st, 3, SQL_PARAM_INPUT, SQL_C_WCHAR, SQL_WLONGVARCHAR, 100, 0, (SQLPOINTER)33, 0, &late));
	EQ(SQLExecute(st), SQL_NEED_DATA);
	FAILS("HY010", SQLExecute(st));
	EQ(SQLParamData(st, &token), SQL_NEED_DATA);
	CHECK(token == (SQLPOINTER)11);
	OK(SQLPutData(st, "one ", 4));
	OK(SQLPutData(st, "two", SQL_NTS));
	EQ(SQLParamData(st, &token), SQL_NEED_DATA);
	CHECK(token == (SQLPOINTER)22);
	OK(SQLPutData(st, "\0\1", 2));
	OK(SQLPutData(st, "\2", 1));
	EQ(SQLParamData(st, &token), SQL_NEED_DATA);
	CHECK(token == (SQLPOINTER)33);
	OK(SQLPutData(st, wide, SQL_NTS));
	OK(SQLParamData(st, &token));
	/* given up, and once more with NULL */
	EQ(SQLExecute(st), SQL_NEED_DATA);
	OK(SQLCancel(st));
	EQ(SQLExecute(st), SQL_NEED_DATA);
	EQ(SQLParamData(st, &token), SQL_NEED_DATA);
	OK(SQLPutData(st, NULL, SQL_NULL_DATA));
	EQ(SQLParamData(st, &token), SQL_NEED_DATA);
	OK(SQLPutData(st, "", 0));
	EQ(SQLParamData(st, &token), SQL_NEED_DATA);
	OK(SQLPutData(st, wide, SQL_NTS));
	OK(SQLParamData(st, &token));
	SQLFreeStmt(st, SQL_RESET_PARAMS);
	/* 4D keeps an empty BLOB as NULL */
	STR(rows("SELECT x, y, w FROM odbc_late ORDER BY id"), "one two|000102|ßtück;NULL|NULL|ßtück");

	/* And out again, in pieces */
	OK(run("SELECT x, y, w FROM odbc_late ORDER BY id"));
	OK(SQLFetch(st));
	WARNS("01004", SQLGetData(st, 1, SQL_C_CHAR, buffer, 4, &n));
	STR(buffer, "one");
	EQ(n, 7);
	WARNS("01004", SQLGetData(st, 1, SQL_C_CHAR, buffer, 0, &n)); /* how much is left? */
	EQ(n, 4);
	WARNS("01004", SQLGetData(st, 1, SQL_C_CHAR, buffer, 4, &n));
	STR(buffer, " tw");
	EQ(SQLGetData(st, 1, SQL_C_CHAR, buffer, 4, &n), SQL_SUCCESS);
	STR(buffer, "o");
	EQ(n, 1);
	EQ(SQLGetData(st, 1, SQL_C_CHAR, buffer, 4, &n), SQL_NO_DATA);
	WARNS("01004", SQLGetData(st, 2, SQL_C_BINARY, buffer, 2, &n));
	EQ(n, 3);
	EQ(SQLGetData(st, 2, SQL_C_BINARY, buffer, 2, &n), SQL_SUCCESS);
	EQ(n, 1);
	EQ(buffer[0], 2);
	EQ(SQLGetData(st, 2, SQL_C_BINARY, buffer, 2, &n), SQL_NO_DATA);
	{
		SQLWCHAR piece[4];

		WARNS("01004", SQLGetData(st, 3, SQL_C_WCHAR, piece, sizeof(piece), &n));
		STR(U(piece), "ßtü");
		OK(SQLGetData(st, 3, SQL_C_WCHAR, piece, sizeof(piece), &n));
		STR(U(piece), "ck");
		EQ(n, 2 * sizeof(SQLWCHAR));
	}
	OK(run("DROP TABLE odbc_late"));
	close_all();
}

static void test_large(void)
{
	size_t size = 1 << 20, i, got = 0;
	unsigned char *blob = malloc(size), *back = calloc(size, 1);
	SQLLEN length = (SQLLEN)size, n;
	SQLRETURN rc;
	char *text;

	if (!open_all("")) {
		return;
	}
	for (i = 0; i < size; i++) {
		blob[i] = (unsigned char)(i % 64 == 0 ? 0 : i % 64 == 1 ? 255 : 'A' + i % 64 - 2);
	}
	table("odbc_large", "y BLOB, x CLOB");
	text = malloc(300001);
	memset(text, 'x', 300000);
	memcpy(text + 299990, "\xF0\x9F\x98\x80 end..", 10);
	text[300000] = '\0';
	OK(SQLBindParameter(st, 1, SQL_PARAM_INPUT, SQL_C_BINARY, SQL_LONGVARBINARY, size, 0, blob, length, &length));
	OK(SQLBindParameter(st, 2, SQL_PARAM_INPUT, SQL_C_CHAR, SQL_LONGVARCHAR, 300000, 0, text, 0, NULL));
	OK(run("INSERT INTO odbc_large VALUES (?, ?)"));
	SQLFreeStmt(st, SQL_RESET_PARAMS);
	OK(run("SELECT y, x FROM odbc_large"));
	OK(SQLFetch(st));
	while (SQL_SUCCEEDED(rc = SQLGetData(st, 1, SQL_C_BINARY, back + got, 100000 < size - got ? 100000 : (SQLLEN)(size - got), &n))) {
		EQ(n, size - got);
		got += (size_t)(n < 100000 ? n : 100000);
		if (got == size) {
			break;
		}
	}
	EQ(got, size);
	CHECK(memcmp(blob, back, size) == 0);
	OK(SQLGetData(st, 2, SQL_C_CHAR, back, (SQLLEN)size, &n));
	EQ(n, 300000);
	CHECK(strcmp((char *)back, text) == 0);
	OK(run("DROP TABLE odbc_large"));
	free(blob);
	free(back);
	free(text);
	close_all();
}

/* ------------------------------------------------------------------------ */
/* Arrays, pages                                                            */
/* ------------------------------------------------------------------------ */

static void test_arrays(void)
{
	SQLINTEGER ids[4] = {1, 2, 3, 4};
	char names[4][8] = {"one", "two", "bad", "four"};
	SQLLEN lengths[4] = {SQL_NTS, SQL_NTS, SQL_NTS, SQL_NULL_DATA}, n;
	SQLUSMALLINT status[4], operation[4] = {SQL_PARAM_PROCEED, SQL_PARAM_PROCEED, SQL_PARAM_PROCEED, SQL_PARAM_PROCEED};
	SQLULEN processed = 0;
	SQLINTEGER column, i, seen = 0;
	SQLLEN row;
	struct { SQLINTEGER id; SQLLEN id_length; char name[4]; SQLLEN name_length; } records[3];
	SQLLEN offset = 0;

	if (!open_all("PageSize=7;")) {
		return;
	}
	table("odbc_arr", "id INT32 NOT NULL, v VARCHAR(20), PRIMARY KEY (id)");
	OK(SQLSetStmtAttrW(st, SQL_ATTR_PARAMSET_SIZE, (SQLPOINTER)4, 0));
	OK(SQLSetStmtAttrW(st, SQL_ATTR_PARAM_STATUS_PTR, status, 0));
	OK(SQLSetStmtAttrW(st, SQL_ATTR_PARAMS_PROCESSED_PTR, &processed, 0));
	OK(SQLBindParameter(st, 1, SQL_PARAM_INPUT, SQL_C_SLONG, SQL_INTEGER, 0, 0, ids, 0, NULL));
	OK(SQLBindParameter(st, 2, SQL_PARAM_INPUT, SQL_C_CHAR, SQL_VARCHAR, 20, 0, names, 8, lengths));
	OK(run("INSERT INTO odbc_arr VALUES (?, ?)"));
	EQ(processed, 4);
	OK(SQLRowCount(st, &n));
	EQ(n, 4);
	EQ(status[3], SQL_PARAM_SUCCESS);
	/* The third is a duplicate now, the second is left out */
	ids[0] = 11; ids[1] = 12; ids[2] = 3; ids[3] = 14;
	operation[1] = SQL_PARAM_IGNORE;
	OK(SQLSetStmtAttrW(st, SQL_ATTR_PARAM_OPERATION_PTR, operation, 0));
	EQ(run("INSERT INTO odbc_arr VALUES (?, ?)"), SQL_SUCCESS_WITH_INFO);
	STR(state_of(SQL_HANDLE_STMT, st), "23000");
	OK(SQLGetDiagFieldW(SQL_HANDLE_STMT, st, 1, SQL_DIAG_ROW_NUMBER, &row, 0, NULL));
	EQ(row, 3);
	CHECK(status[0] == SQL_PARAM_SUCCESS && status[1] == SQL_PARAM_UNUSED && status[2] == SQL_PARAM_ERROR && status[3] == SQL_PARAM_SUCCESS);
	/* a value that cannot be converted, with its place */
	OK(SQLSetStmtAttrW(st, SQL_ATTR_PARAM_OPERATION_PTR, NULL, 0));
	OK(SQLSetStmtAttrW(st, SQL_ATTR_PARAMSET_SIZE, (SQLPOINTER)2, 0));
	memcpy(names, "21\0\0\0\0\0\0twenty", 15);
	OK(SQLBindParameter(st, 1, SQL_PARAM_INPUT, SQL_C_CHAR, SQL_INTEGER, 0, 0, names, 8, NULL));
	OK(SQLBindParameter(st, 2, SQL_PARAM_INPUT, SQL_C_CHAR, SQL_VARCHAR, 20, 0, names, 8, NULL));
	EQ(run("INSERT INTO odbc_arr VALUES (?, ?)"), SQL_SUCCESS_WITH_INFO);
	STR(state_of(SQL_HANDLE_STMT, st), "22018");
	OK(SQLGetDiagFieldW(SQL_HANDLE_STMT, st, 1, SQL_DIAG_ROW_NUMBER, &row, 0, NULL));
	OK(SQLGetDiagFieldW(SQL_HANDLE_STMT, st, 1, SQL_DIAG_COLUMN_NUMBER, &column, 0, NULL));
	EQ(row, 2);
	EQ(column, 1);
	FAILS("HYC00", run("SELECT * FROM odbc_arr WHERE id = ? AND v = ?"));
	SQLFreeStmt(st, SQL_RESET_PARAMS);
	OK(SQLSetStmtAttrW(st, SQL_ATTR_PARAMSET_SIZE, (SQLPOINTER)1, 0));
	OK(SQLSetStmtAttrW(st, SQL_ATTR_PARAM_STATUS_PTR, NULL, 0));
	OK(SQLSetStmtAttrW(st, SQL_ATTR_PARAMS_PROCESSED_PTR, NULL, 0));
	STR(rows("SELECT id, v FROM odbc_arr ORDER BY id"), "1|one;2|two;3|bad;4|NULL;11|one;14|NULL;21|21");

	/* Three rows at a time, bound by row, with truncation */
	OK(SQLSetStmtAttrW(st, SQL_ATTR_ROW_ARRAY_SIZE, (SQLPOINTER)3, 0));
	OK(SQLSetStmtAttrW(st, SQL_ATTR_ROW_BIND_TYPE, (SQLPOINTER)sizeof(records[0]), 0));
	OK(SQLSetStmtAttrW(st, SQL_ATTR_ROW_STATUS_PTR, status, 0));
	OK(SQLSetStmtAttrW(st, SQL_ATTR_ROWS_FETCHED_PTR, &processed, 0));
	OK(SQLSetStmtAttrW(st, SQL_ATTR_ROW_BIND_OFFSET_PTR, &offset, 0));
	OK(SQLBindCol(st, 1, SQL_C_SLONG, &records[0].id, 0, &records[0].id_length));
	OK(SQLBindCol(st, 2, SQL_C_CHAR, records[0].name, 3, &records[0].name_length));
	OK(run("SELECT id, v FROM odbc_arr ORDER BY id"));
	EQ(SQLFetch(st), SQL_SUCCESS_WITH_INFO);
	EQ(processed, 3);
	EQ(status[0], SQL_ROW_SUCCESS_WITH_INFO);
	EQ(records[2].id, 3);
	STR(records[2].name, "ba");
	EQ(records[2].name_length, 3);
	EQ(SQLFetchScroll(st, SQL_FETCH_NEXT, 0), SQL_SUCCESS_WITH_INFO);
	EQ(records[0].name_length, SQL_NULL_DATA);
	EQ(records[1].id, 11);
	EQ(SQLFetch(st), SQL_SUCCESS);
	EQ(processed, 1);
	EQ(records[0].id, 21);
	EQ(status[1], SQL_ROW_NOROW);
	EQ(SQLFetch(st), SQL_NO_DATA);
	EQ(processed, 0);
#ifndef VIA_MANAGER
	FAILS("HY106", SQLFetchScroll(st, SQL_FETCH_FIRST, 0));
#endif
	SQLFreeStmt(st, SQL_CLOSE);
	SQLFreeStmt(st, SQL_UNBIND);
	OK(SQLSetStmtAttrW(st, SQL_ATTR_ROW_ARRAY_SIZE, (SQLPOINTER)1, 0));
	OK(SQLSetStmtAttrW(st, SQL_ATTR_ROW_STATUS_PTR, NULL, 0));
	OK(SQLSetStmtAttrW(st, SQL_ATTR_ROWS_FETCHED_PTR, NULL, 0));
	OK(SQLSetStmtAttrW(st, SQL_ATTR_ROW_BIND_OFFSET_PTR, NULL, 0));

	/* Several pages of seven rows, and a limit */
	OK(SQLPrepareW(st, W("INSERT INTO odbc_arr VALUES (?, 'x')"), SQL_NTS));
	OK(SQLBindParameter(st, 1, SQL_PARAM_INPUT, SQL_C_SLONG, SQL_INTEGER, 0, 0, &i, 0, NULL));
	for (i = 100; i < 130; i++) {
		OK(SQLExecute(st));
	}
	SQLFreeStmt(st, SQL_RESET_PARAMS);
	OK(run("SELECT id FROM odbc_arr WHERE id >= 100 ORDER BY id"));
	while (SQL_SUCCEEDED(SQLFetch(st))) {
		OK(SQLGetData(st, 1, SQL_C_SLONG, &i, 0, NULL));
		EQ(i, 100 + seen);
		seen++;
	}
	EQ(seen, 30);
	OK(run("SELECT id FROM odbc_arr WHERE id >= 100 ORDER BY id")); /* left in the middle */
	OK(SQLFetch(st));
	SQLFreeStmt(st, SQL_CLOSE);
	OK(SQLSetStmtAttrW(st, SQL_ATTR_MAX_ROWS, (SQLPOINTER)2, 0));
	STR(rows("SELECT id FROM odbc_arr ORDER BY id"), "1;2");
	OK(SQLSetStmtAttrW(st, SQL_ATTR_MAX_ROWS, (SQLPOINTER)0, 0));
	OK(run("DROP TABLE odbc_arr"));
	close_all();
}

/* ------------------------------------------------------------------------ */
/* Transactions                                                             */
/* ------------------------------------------------------------------------ */

static void test_transactions(void)
{
	SQLUINTEGER n;

	if (!open_all("PageSize=2;")) {
		return;
	}
	table("odbc_tx", "id INT32 NOT NULL, PRIMARY KEY (id)");
	OK(run("INSERT INTO odbc_tx VALUES (1)"));
	OKD(SQLSetConnectAttrW(dbc, SQL_ATTR_AUTOCOMMIT, (SQLPOINTER)SQL_AUTOCOMMIT_OFF, 0));
	OKD(SQLEndTran(SQL_HANDLE_DBC, dbc, SQL_COMMIT)); /* nothing to do */
	OK(run("INSERT INTO odbc_tx VALUES (2)"));
	STR(rows("SELECT id FROM odbc_tx ORDER BY id"), "1;2");
	OKD(SQLEndTran(SQL_HANDLE_DBC, dbc, SQL_ROLLBACK));
	STR(rows("SELECT id FROM odbc_tx ORDER BY id"), "1");
	OK(run("INSERT INTO odbc_tx VALUES (3)"));
	OKD(SQLEndTran(SQL_HANDLE_ENV, env, SQL_COMMIT));
	STR(rows("SELECT id FROM odbc_tx ORDER BY id"), "1;3");
	/* An error in between: 4D would end the transaction and tell nobody */
	OK(run("INSERT INTO odbc_tx VALUES (4)"));
	FAILS("23000", run("INSERT INTO odbc_tx VALUES (4)"));
	FAILS("42S22", run("SELECT nope FROM odbc_tx"));
	bind_text(1, "4"); /* refused by 4D at first, then sent as a number */
	STR(rows("SELECT id FROM odbc_tx WHERE id = ?"), "4");
	SQLFreeStmt(st, SQL_RESET_PARAMS);
	OK(run("INSERT INTO odbc_tx VALUES (5)"));
	STR(rows("SELECT id FROM odbc_tx ORDER BY id"), "1;3;4;5");
	/* Some errors end 4D's transaction, others do not, whatever their number */
	FAILS("22012", run("SELECT ID / 0 FROM Types"));
	FAILS("22012", run("SELECT ID FROM Types WHERE ID / 0 = 1"));
	FAILS("42000", run("SELEC nothing"));
	OK(run("INSERT INTO odbc_tx VALUES (50)"));
	FAILS("42000", run("SELEC nothing"));
	OKD(SQLEndTran(SQL_HANDLE_DBC, dbc, SQL_COMMIT));
	OKD(SQLSetConnectAttrW(dbc, SQL_ATTR_AUTOCOMMIT, (SQLPOINTER)SQL_AUTOCOMMIT_ON, 0));
	OK(run("ROLLBACK TRANSACTION")); /* straight to 4D: is there one left? */
	STR(rows("SELECT id FROM odbc_tx ORDER BY id"), "1;3;4;5;50");
	OK(run("DELETE FROM odbc_tx WHERE id = 4 OR id = 5 OR id = 50"));
	OKD(SQLSetConnectAttrW(dbc, SQL_ATTR_AUTOCOMMIT, (SQLPOINTER)SQL_AUTOCOMMIT_OFF, 0));
	/* as the first statement, when there is nothing to lose yet */
	FAILS("42000", run("SELEC nothing"));
	FAILS("22012", run("SELECT ID / 0 FROM Types"));
	FAILS("42S22", run("SELECT nope FROM odbc_tx"));
	OK(run("INSERT INTO odbc_tx VALUES (4)"));
	OKD(SQLEndTran(SQL_HANDLE_DBC, dbc, SQL_COMMIT));
	OKD(SQLSetConnectAttrW(dbc, SQL_ATTR_AUTOCOMMIT, (SQLPOINTER)SQL_AUTOCOMMIT_ON, 0));
	OK(run("ROLLBACK TRANSACTION"));
	STR(rows("SELECT id FROM odbc_tx ORDER BY id"), "1;3;4");
	OKD(SQLSetConnectAttrW(dbc, SQL_ATTR_AUTOCOMMIT, (SQLPOINTER)SQL_AUTOCOMMIT_OFF, 0));
	/* rolled back, and really so */
	OK(run("INSERT INTO odbc_tx VALUES (5)"));
	FAILS("42000", run("SELEC nothing"));
	OK(run("INSERT INTO odbc_tx VALUES (50)"));
	OKD(SQLEndTran(SQL_HANDLE_DBC, dbc, SQL_ROLLBACK));
	OKD(SQLSetConnectAttrW(dbc, SQL_ATTR_AUTOCOMMIT, (SQLPOINTER)SQL_AUTOCOMMIT_ON, 0));
	OK(run("COMMIT TRANSACTION"));
	STR(rows("SELECT id FROM odbc_tx ORDER BY id"), "1;3;4");
	OK(run("DELETE FROM odbc_tx WHERE id = 4"));
	OKD(SQLSetConnectAttrW(dbc, SQL_ATTR_AUTOCOMMIT, (SQLPOINTER)SQL_AUTOCOMMIT_OFF, 0));
	/* the application's own statement ends them all, too */
	OK(run("INSERT INTO odbc_tx VALUES (4)"));
	FAILS("42000", run("SELEC nothing"));
	OK(run("COMMIT TRANSACTION"));
	OKD(SQLSetConnectAttrW(dbc, SQL_ATTR_AUTOCOMMIT, (SQLPOINTER)SQL_AUTOCOMMIT_ON, 0));
	OK(run("ROLLBACK TRANSACTION"));
	STR(rows("SELECT id FROM odbc_tx ORDER BY id"), "1;3;4");
	OK(run("DELETE FROM odbc_tx WHERE id = 4"));
	OKD(SQLSetConnectAttrW(dbc, SQL_ATTR_AUTOCOMMIT, (SQLPOINTER)SQL_AUTOCOMMIT_OFF, 0));
	OK(run("INSERT INTO odbc_tx VALUES (4)"));
	OK(run("INSERT INTO odbc_tx VALUES (5)"));
	/* a cursor lives on */
	OK(run("SELECT id FROM odbc_tx ORDER BY id"));
	OK(SQLFetch(st));
	OKD(SQLEndTran(SQL_HANDLE_DBC, dbc, SQL_ROLLBACK));
	OK(SQLFetch(st));
	STR(rows("SELECT id FROM odbc_tx ORDER BY id"), "1;3");
	OK(run("INSERT INTO odbc_tx VALUES (6)"));
	OK(run("UPDATE odbc_tx SET id = 7 WHERE id = 6"));
	{
		SQLLEN count = 0;

		OK(SQLRowCount(st, &count)); /* of the UPDATE, not of what the driver sends around it */
		EQ(count, 1);
	}
	EQ(SQLDisconnect(dbc), SQL_ERROR);
	STR(state_of(SQL_HANDLE_DBC, dbc), "25000");
	OKD(SQLSetConnectAttrW(dbc, SQL_ATTR_AUTOCOMMIT, (SQLPOINTER)SQL_AUTOCOMMIT_ON, 0)); /* commits */
	OKD(SQLGetConnectAttrW(dbc, SQL_ATTR_AUTOCOMMIT, &n, 0, NULL));
	EQ(n, SQL_AUTOCOMMIT_ON);
	OKD(SQLEndTran(SQL_HANDLE_DBC, dbc, SQL_ROLLBACK)); /* too late */
	STR(rows("SELECT id FROM odbc_tx ORDER BY id"), "1;3;7");
	close_all();

	/* Without the safety net the driver at least says what happened. */
	if (!open_all("StatementRollback=0;")) {
		return;
	}
	OKD(SQLSetConnectAttrW(dbc, SQL_ATTR_AUTOCOMMIT, (SQLPOINTER)SQL_AUTOCOMMIT_OFF, 0));
	OK(run("INSERT INTO odbc_tx VALUES (8)"));
	FAILS("42000", run("SELEC nothing"));
	FAILS("25S03", run("INSERT INTO odbc_tx VALUES (9)"));
	EQ(SQLEndTran(SQL_HANDLE_DBC, dbc, SQL_COMMIT), SQL_ERROR);
	STR(state_of(SQL_HANDLE_DBC, dbc), "25S03");
	STR(rows("SELECT id FROM odbc_tx ORDER BY id"), "1;3;7");
	OK(run("INSERT INTO odbc_tx VALUES (8)"));
	FAILS("23000", run("INSERT INTO odbc_tx VALUES (8)"));
	OKD(SQLEndTran(SQL_HANDLE_DBC, dbc, SQL_ROLLBACK));
	FAILS("42000", run("SELEC nothing"));
	OK(run("INSERT INTO odbc_tx VALUES (9)"));
	OKD(SQLEndTran(SQL_HANDLE_DBC, dbc, SQL_COMMIT));
	OKD(SQLSetConnectAttrW(dbc, SQL_ATTR_AUTOCOMMIT, (SQLPOINTER)SQL_AUTOCOMMIT_ON, 0));
	OK(run("ROLLBACK TRANSACTION"));
	STR(rows("SELECT id FROM odbc_tx ORDER BY id"), "1;3;7;9");
	OK(run("DROP TABLE odbc_tx"));
	close_all();
}

/* Those that the application starts in SQL, and statements outside of any */
static void autocommit(SQLUINTEGER on)
{
	OKD(SQLSetConnectAttrW(dbc, SQL_ATTR_AUTOCOMMIT, (SQLPOINTER)(uintptr_t)on, 0));
}

/* What is stored, whatever may still be open. */
static const char *stored(const char *sql)
{
	OK(run("ROLLBACK TRANSACTION"));
	OK(run("ROLLBACK TRANSACTION"));
	OK(run("ROLLBACK TRANSACTION"));
	return rows(sql);
}

#define IDS "SELECT id FROM odbc_sql ORDER BY id"
#define CLEAN() OK(run("DELETE FROM odbc_sql WHERE id > 1"))

static void test_sql_transactions(void)
{
	static const struct { const char *sql, *state; } bad[] = {
		{"INSERT INTO odbc_sql VALUES (1)", "23000"}, /* ends 4D's transaction */
		{"SELEC nothing", "42000"}, /* leaves it open */
	};
	int i;

	if (!open_all("")) {
		return;
	}
	table("odbc_sql", "id INT32 NOT NULL, PRIMARY KEY (id)");
	OK(run("INSERT INTO odbc_sql VALUES (1)"));
	for (i = 0; i < 2; i++) {
		/* an error undoes that statement only */
		OK(run("-- by hand\n/* START */ start transaction"));
		OK(run("INSERT INTO odbc_sql VALUES (5)"));
		FAILS(bad[i].state, run(bad[i].sql));
		OK(run("INSERT INTO odbc_sql VALUES (6)"));
		OK(run("ROLLBACK TRANSACTION"));
		STR(stored(IDS), "1");
		OK(run("START TRANSACTION"));
		OK(run("INSERT INTO odbc_sql VALUES (5)"));
		FAILS(bad[i].state, run(bad[i].sql));
		OK(run("INSERT INTO odbc_sql VALUES (6)"));
		OK(run("COMMIT TRANSACTION"));
		STR(stored(IDS), "1;5;6");
		CLEAN();
		/* also as the first statement in it */
		OK(run("START TRANSACTION"));
		FAILS(bad[i].state, run(bad[i].sql));
		OK(run("INSERT INTO odbc_sql VALUES (5)"));
		OK(run("ROLLBACK TRANSACTION"));
		STR(stored(IDS), "1");
		/* the only work so far was done in an inner one */
		OK(run("START TRANSACTION"));
		OK(run("START TRANSACTION"));
		OK(run("INSERT INTO odbc_sql VALUES (5)"));
		OK(run("COMMIT TRANSACTION"));
		FAILS(bad[i].state, run(bad[i].sql));
		OK(run("INSERT INTO odbc_sql VALUES (6)"));
		OK(run("COMMIT TRANSACTION"));
		STR(stored(IDS), "1;5;6");
		CLEAN();
		/* in an inner one with something to lose it undoes them all, and the driver insists on that */
		OK(run("START TRANSACTION"));
		OK(run("INSERT INTO odbc_sql VALUES (5)"));
		OK(run("START TRANSACTION"));
		OK(run("INSERT INTO odbc_sql VALUES (6)"));
		FAILS(bad[i].state, run(bad[i].sql));
		FAILS("25S03", run("INSERT INTO odbc_sql VALUES (7)"));
		FAILS("25S03", run("START TRANSACTION"));
		FAILS("25S03", run("COMMIT TRANSACTION"));
		OK(run("ROLLBACK TRANSACTION"));
		FAILS("25S03", run("INSERT INTO odbc_sql VALUES (7)"));
		FAILS("25S03", run("COMMIT TRANSACTION"));
		STR(stored(IDS), "1");
		/* and there is nothing to undo as long as nothing was changed */
		OK(run("START TRANSACTION"));
		OK(run("START TRANSACTION"));
		FAILS(bad[i].state, run(bad[i].sql));
		OK(run("INSERT INTO odbc_sql VALUES (5)"));
		OK(run("ROLLBACK TRANSACTION"));
		OK(run("INSERT INTO odbc_sql VALUES (6)"));
		OK(run("COMMIT TRANSACTION"));
		STR(stored(IDS), "1;6");
		CLEAN();
	}

	/* one within the other */
	OK(run("START TRANSACTION"));
	OK(run("INSERT INTO odbc_sql VALUES (5)"));
	OK(run("START TRANSACTION"));
	OK(run("INSERT INTO odbc_sql VALUES (6)"));
	OK(run("ROLLBACK TRANSACTION"));
	OK(run("START TRANSACTION"));
	OK(run("INSERT INTO odbc_sql VALUES (7)"));
	OK(run("COMMIT TRANSACTION"));
	OK(run("INSERT INTO odbc_sql VALUES (8)"));
	OK(run("COMMIT TRANSACTION"));
	STR(stored(IDS), "1;5;7;8");
	CLEAN();

	/* Manual commit from here on belongs to the one that is open */
	OK(run("START TRANSACTION"));
	OK(run("INSERT INTO odbc_sql VALUES (5)"));
	autocommit(SQL_AUTOCOMMIT_ON); /* no change, so nothing is committed */
	autocommit(SQL_AUTOCOMMIT_OFF);
	OK(run("INSERT INTO odbc_sql VALUES (6)"));
	OKD(SQLEndTran(SQL_HANDLE_DBC, dbc, SQL_ROLLBACK));
	autocommit(SQL_AUTOCOMMIT_ON);
	STR(stored(IDS), "1");
	OK(run("START TRANSACTION"));
	OK(run("INSERT INTO odbc_sql VALUES (5)"));
	autocommit(SQL_AUTOCOMMIT_OFF);
	OK(run("INSERT INTO odbc_sql VALUES (6)"));
	autocommit(SQL_AUTOCOMMIT_ON); /* commits */
	STR(stored(IDS), "1;5;6");
	CLEAN();

	/* nested by the application in manual commit mode */
	autocommit(SQL_AUTOCOMMIT_OFF);
	OK(run("INSERT INTO odbc_sql VALUES (5)"));
	OK(run("START TRANSACTION"));
	OK(run("INSERT INTO odbc_sql VALUES (6)"));
	OK(run("ROLLBACK TRANSACTION"));
	OK(run("INSERT INTO odbc_sql VALUES (7)"));
	OKD(SQLEndTran(SQL_HANDLE_DBC, dbc, SQL_COMMIT));
	OK(run("INSERT INTO odbc_sql VALUES (8)"));
	OK(run("START TRANSACTION"));
	OK(run("COMMIT TRANSACTION"));
	OKD(SQLEndTran(SQL_HANDLE_DBC, dbc, SQL_ROLLBACK));
	autocommit(SQL_AUTOCOMMIT_ON);
	STR(stored(IDS), "1;5;7");
	CLEAN();

	/* what is open at the end is not stored */
	OK(run("START TRANSACTION"));
	OK(run("INSERT INTO odbc_sql VALUES (5)"));
	close_all();

	if (!open_all("StatementRollback=0;")) {
		return;
	}
	STR(stored(IDS), "1");
	OK(run("START TRANSACTION"));
	OK(run("INSERT INTO odbc_sql VALUES (5)"));
	FAILS("42000", run("SELEC nothing"));
	FAILS("25S03", run("INSERT INTO odbc_sql VALUES (6)"));
	FAILS("25S03", run("COMMIT TRANSACTION"));
	STR(stored(IDS), "1");
	OK(run("DROP TABLE odbc_sql"));
	close_all();
}

/* Not through the driver manager of Windows: in auto-commit mode it says that
 * SQLEndTran has succeeded, and does not tell the driver. */
static void test_sql_end_tran(void)
{
	if (!open_all("")) {
		return;
	}
	table("odbc_sql", "id INT32 NOT NULL, PRIMARY KEY (id)");
	OK(run("INSERT INTO odbc_sql VALUES (1)"));
	/* SQLEndTran ends those of SQL as well, all of them */
	OK(run("START TRANSACTION"));
	OK(run("INSERT INTO odbc_sql VALUES (5)"));
	FAILS("42000", run("SELEC nothing"));
	OK(run("START TRANSACTION"));
	OK(run("INSERT INTO odbc_sql VALUES (6)"));
	OKD(SQLEndTran(SQL_HANDLE_DBC, dbc, SQL_COMMIT));
	STR(stored(IDS), "1;5;6");
	CLEAN();
	OK(run("START TRANSACTION"));
	OK(run("INSERT INTO odbc_sql VALUES (5)"));
	OKD(SQLEndTran(SQL_HANDLE_DBC, dbc, SQL_ROLLBACK));
	OK(run("COMMIT TRANSACTION"));
	STR(stored(IDS), "1");
	OK(run("DROP TABLE odbc_sql"));
	close_all();
}

/* 4D keeps the rows that a statement had changed before it failed. */
static void test_all_or_nothing(void)
{
#define VALUES "SELECT v FROM odbc_all ORDER BY id"
	SQLINTEGER numbers[3] = {100, 200, 300}, above[3] = {4, 0, 4};
	SQLUSMALLINT status[3];
	SQLLEN count;
	int i;

	if (!open_all("")) {
		return;
	}
	table("odbc_all", "id INT32 NOT NULL, n INT32, v INT32, PRIMARY KEY (id)");
	OK(run("INSERT INTO odbc_all VALUES (1, 1, 7)"));
	OK(run("INSERT INTO odbc_all VALUES (2, 2, 7)"));
	OK(run("INSERT INTO odbc_all VALUES (3, 0, 7)"));
	OK(run("INSERT INTO odbc_all VALUES (4, 5, 7)"));
	FAILS("22012", run("UPDATE odbc_all SET v = 100 / n"));
	STR(rows(VALUES), "7;7;7;7");
	FAILS("22012", run("/* all */ update odbc_all SET v = 100 / n"));
	STR(rows(VALUES), "7;7;7;7");
	OK(run("UPDATE odbc_all SET v = 8 WHERE id < 3"));
	OK(SQLRowCount(st, &count)); /* of the UPDATE, not of what the driver sends around it */
	EQ(count, 2);
	EQ(run("UPDATE odbc_all SET v = 8 WHERE id < 0"), SQL_NO_DATA);
	OK(run("ROLLBACK TRANSACTION")); /* it was committed */
	STR(rows(VALUES), "8;8;7;7");

	/* A single row needs no transaction, whatever its text says; the recording shows that there is none */
	table("odbc_copy", "id INT32 NOT NULL, [select] VARCHAR(40), PRIMARY KEY (id)");
	OK(run("INSERT INTO odbc_copy (id, [select]) VALUES (1, '(SELECT 1), (2)') -- SELECT"));
	STR(rows("SELECT * FROM odbc_copy"), "1|(SELECT 1), (2)");
	table("odbc_copy", "id INT32 NOT NULL, PRIMARY KEY (id)");
	CHECK(run("INSERT INTO odbc_copy (id) SELECT v FROM odbc_all") == SQL_ERROR);
	STR(rows("SELECT id FROM odbc_copy ORDER BY id"), "");
	CHECK(run("INSERT INTO odbc_copy VALUES (1), (2), (1)") == SQL_ERROR);
	STR(rows("SELECT id FROM odbc_copy ORDER BY id"), "");
	OK(run("INSERT INTO odbc_copy (id) (SELECT id FROM odbc_all)"));
	OK(SQLRowCount(st, &count));
	EQ(count, 4);
	OK(run("INSERT INTO odbc_copy VALUES (5), (6)"));
	OK(run("DELETE FROM odbc_copy WHERE id > 1"));
	OK(run("ROLLBACK TRANSACTION"));
	STR(rows("SELECT id FROM odbc_copy ORDER BY id"), "1");

	/* Each set of parameters is a statement of its own */
	OK(SQLBindParameter(st, 1, SQL_PARAM_INPUT, SQL_C_SLONG, SQL_INTEGER, 0, 0, numbers, 0, NULL));
	OK(SQLBindParameter(st, 2, SQL_PARAM_INPUT, SQL_C_SLONG, SQL_INTEGER, 0, 0, above, 0, NULL));
	OK(SQLSetStmtAttrW(st, SQL_ATTR_PARAMSET_SIZE, (SQLPOINTER)3, 0));
	OK(SQLSetStmtAttrW(st, SQL_ATTR_PARAM_STATUS_PTR, status, 0));
	above[0] = above[2] = 3;
	EQ(run("UPDATE odbc_all SET v = ? / n WHERE id > ?"), SQL_SUCCESS_WITH_INFO);
	STR(state_of(SQL_HANDLE_STMT, st), "22012");
	CHECK(status[0] == SQL_PARAM_SUCCESS && status[1] == SQL_PARAM_ERROR && status[2] == SQL_PARAM_SUCCESS);
	OK(SQLRowCount(st, &count));
	EQ(count, 2);
	SQLFreeStmt(st, SQL_CLOSE);
	OK(SQLSetStmtAttrW(st, SQL_ATTR_PARAMSET_SIZE, (SQLPOINTER)1, 0));
	SQLFreeStmt(st, SQL_RESET_PARAMS);
	STR(rows(VALUES), "8;8;7;60");

	/* In a transaction of SQL: the failing set only, or all if it is an inner one */
	for (i = 1; i <= 2; i++) {
		int level;

		OK(run("START TRANSACTION"));
		OK(run("UPDATE odbc_all SET v = 9 WHERE id = 1"));
		for (level = 1; level < i; level++) {
			OK(run("START TRANSACTION"));
		}
		SQLFreeStmt(st, SQL_CLOSE);
		OK(SQLBindParameter(st, 1, SQL_PARAM_INPUT, SQL_C_SLONG, SQL_INTEGER, 0, 0, numbers, 0, NULL));
		OK(SQLBindParameter(st, 2, SQL_PARAM_INPUT, SQL_C_SLONG, SQL_INTEGER, 0, 0, above, 0, NULL));
		OK(SQLSetStmtAttrW(st, SQL_ATTR_PARAMSET_SIZE, (SQLPOINTER)3, 0));
		EQ(run("UPDATE odbc_all SET v = ? / n WHERE id > ?"), i == 1 ? SQL_SUCCESS_WITH_INFO : SQL_ERROR);
		STR(state_of(SQL_HANDLE_STMT, st), "22012");
		EQ(status[0], i == 1 ? SQL_PARAM_SUCCESS : SQL_PARAM_ERROR); /* undone with the rest */
		EQ(status[1], SQL_PARAM_ERROR);
		EQ(status[2], i == 1 ? SQL_PARAM_SUCCESS : SQL_PARAM_UNUSED);
		SQLFreeStmt(st, SQL_CLOSE);
		OK(SQLSetStmtAttrW(st, SQL_ATTR_PARAMSET_SIZE, (SQLPOINTER)1, 0));
		SQLFreeStmt(st, SQL_RESET_PARAMS);
		if (i == 1) {
			OK(run("COMMIT TRANSACTION"));
		}
		STR(stored(VALUES), "9;8;7;60");
	}
	OK(run("DROP TABLE odbc_copy"));
	OK(run("DROP TABLE odbc_all"));
	close_all();
}

/* ------------------------------------------------------------------------ */
/* Catalogue and functions                                                  */
/* ------------------------------------------------------------------------ */

static void test_catalog(void)
{
	SQLWCHAR *none = NULL, name[50];
	SQLSMALLINT count, type;
	SQLULEN size;

	if (!open_all("")) {
		return;
	}
	OK(run("DROP VIEW IF EXISTS odbc_view"));
	OK(run("DROP TABLE IF EXISTS odbc_child"));
	table("odbc_parent", "a INT32 NOT NULL, b VARCHAR(12) NOT NULL, c TIMESTAMP, PRIMARY KEY (a, b)");
	table("odbc_child", "id INT32 NOT NULL, a INT32, b VARCHAR(12), note CLOB, r REAL, t INTERVAL, y BLOB, u UUID, bo BOOLEAN, s INT16, q INT64,"
		" PRIMARY KEY (id), CONSTRAINT odbc_fk FOREIGN KEY (a, b) REFERENCES odbc_parent (a, b) ON DELETE CASCADE");
	OK(run("CREATE INDEX odbc_index ON odbc_child (a, r)"));
	OK(run("CREATE VIEW odbc_view AS SELECT id, note FROM odbc_child"));
	SQLFreeStmt(st, SQL_CLOSE);

	OK(SQLTablesW(st, none, 0, none, 0, W("odbc\\_%"), SQL_NTS, none, 0));
	OK(SQLNumResultCols(st, &count));
	EQ(count, 5);
	OK(SQLDescribeColW(st, 3, name, 50, NULL, &type, &size, NULL, NULL));
	STR(U(name), "TABLE_NAME");
	EQ(type, SQL_WVARCHAR);
	STR(rows(NULL), "NULL|NULL|odbc_child|TABLE|NULL;NULL|NULL|odbc_parent|TABLE|NULL;NULL|NULL|odbc_view|VIEW|NULL");
	OK(SQLTablesW(st, none, 0, none, 0, W("ODBC_%"), SQL_NTS, W("'VIEW', 'SYSTEM TABLE'"), SQL_NTS));
	STR(rows(NULL), "NULL|NULL|odbc_view|VIEW|NULL");
	OK(SQLTablesW(st, W(""), 0, W(""), 0, W(""), 0, W("%"), SQL_NTS));
	STR(rows(NULL), "NULL|NULL|NULL|TABLE|NULL;NULL|NULL|NULL|VIEW|NULL");
	OK(SQLTablesW(st, W("%"), SQL_NTS, W(""), 0, W(""), 0, W(""), 0));
	STR(rows(NULL), "");
	OK(SQLTablesW(st, none, 0, none, 0, W("odbcXchild"), SQL_NTS, none, 0));
	STR(rows(NULL), "");

	OK(SQLColumnsW(st, none, 0, none, 0, W("odbc_child"), SQL_NTS, none, 0));
	OK(SQLNumResultCols(st, &count));
	EQ(count, 18);
	STR(rows(NULL),
		"NULL|NULL|odbc_child|id|4|INT|10|4|0|10|0|NULL|NULL|4|NULL|NULL|1|NO;"
		"NULL|NULL|odbc_child|a|4|INT|10|4|0|10|1|NULL|NULL|4|NULL|NULL|2|YES;"
		"NULL|NULL|odbc_child|b|-9|VARCHAR|12|24|NULL|NULL|1|NULL|NULL|-9|NULL|24|3|YES;"
		"NULL|NULL|odbc_child|note|-10|CLOB|1073741823|2147483646|NULL|NULL|1|NULL|NULL|-10|NULL|2147483646|4|YES;"
		"NULL|NULL|odbc_child|r|8|REAL|53|8|NULL|2|1|NULL|NULL|8|NULL|NULL|5|YES;"
		"NULL|NULL|odbc_child|t|92|INTERVAL|12|6|3|NULL|1|NULL|NULL|9|2|NULL|6|YES;"
		"NULL|NULL|odbc_child|y|-4|BLOB|2147483647|2147483647|NULL|NULL|1|NULL|NULL|-4|NULL|2147483647|7|YES;"
		"NULL|NULL|odbc_child|u|-9|UUID|32|64|NULL|NULL|1|NULL|NULL|-9|NULL|64|8|YES;"
		"NULL|NULL|odbc_child|bo|-7|BOOLEAN|1|1|NULL|NULL|1|NULL|NULL|-7|NULL|NULL|9|YES;"
		"NULL|NULL|odbc_child|s|5|SMALLINT|5|2|0|10|1|NULL|NULL|5|NULL|NULL|10|YES;"
		"NULL|NULL|odbc_child|q|-5|INT64|19|8|0|10|1|NULL|NULL|-5|NULL|NULL|11|YES");
	OK(SQLColumnsW(st, none, 0, none, 0, W("odbc_view"), SQL_NTS, W("n%"), SQL_NTS));
	CHECK(strstr(rows(NULL), "NULL|NULL|odbc_view|NOTE|-10|CLOB|1073741823|2147483646|NULL|NULL|2|") != NULL);
	/* identifiers instead of patterns */
	OK(SQLSetStmtAttrW(st, SQL_ATTR_METADATA_ID, (SQLPOINTER)SQL_TRUE, 0));
	OK(SQLColumnsW(st, W(""), 0, W(""), 0, W("\"odbc_parent\""), SQL_NTS, W("C"), SQL_NTS));
	CHECK(strstr(rows(NULL), "|c|91|TIMESTAMP|10|6|NULL|NULL|1|NULL|NULL|9|1|NULL|3|YES") != NULL);
	OK(SQLSetStmtAttrW(st, SQL_ATTR_METADATA_ID, (SQLPOINTER)SQL_FALSE, 0));

	OK(SQLPrimaryKeysW(st, none, 0, none, 0, W("odbc_parent"), SQL_NTS));
	STR(rows(NULL), "NULL|NULL|odbc_parent|a|1|NULL;NULL|NULL|odbc_parent|b|2|NULL");
	OK(SQLForeignKeysW(st, none, 0, none, 0, none, 0, none, 0, none, 0, W("odbc_child"), SQL_NTS));
	OK(SQLNumResultCols(st, &count));
	EQ(count, 14);
	{
		const char *all = rows(NULL);

		CHECK(strstr(all, "NULL|NULL|odbc_parent|a|NULL|NULL|odbc_child|a|1|3|0|odbc_fk") == all);
		CHECK(strstr(all, "NULL|NULL|odbc_parent|b|NULL|NULL|odbc_child|b|2|3|0|odbc_fk") != NULL);
	}
	OK(SQLForeignKeysW(st, none, 0, none, 0, W("odbc_parent"), SQL_NTS, none, 0, none, 0, none, 0));
	CHECK(strstr(rows(NULL), "odbc_child") != NULL);
	OK(SQLForeignKeysW(st, none, 0, none, 0, W("odbc_child"), SQL_NTS, none, 0, none, 0, none, 0));
	STR(rows(NULL), "");
	OK(SQLStatisticsW(st, none, 0, none, 0, W("odbc_child"), SQL_NTS, SQL_INDEX_ALL, SQL_QUICK));
	{
		const char *all = rows(NULL);

		CHECK(strstr(all, "NULL|NULL|odbc_child|0|NULL|") == all);
		CHECK(strstr(all, "|1|id|A|NULL|NULL|NULL") != NULL);
		CHECK(strstr(all, "NULL|NULL|odbc_child|1|NULL|odbc_index|3|1|a|A|NULL|NULL|NULL;NULL|NULL|odbc_child|1|NULL|odbc_index|3|2|r|A|") != NULL);
	}
	OK(SQLStatisticsW(st, none, 0, none, 0, W("odbc_child"), SQL_NTS, SQL_INDEX_UNIQUE, SQL_QUICK));
	CHECK(!strstr(rows(NULL), "odbc_index"));
	OK(SQLSpecialColumnsW(st, SQL_BEST_ROWID, none, 0, none, 0, W("odbc_parent"), SQL_NTS, SQL_SCOPE_CURROW, SQL_NULLABLE));
	STR(rows(NULL), "2|a|4|INT|10|4|0|1;2|b|-9|VARCHAR|12|24|NULL|1");
	OK(SQLSpecialColumnsW(st, SQL_ROWVER, none, 0, none, 0, W("odbc_parent"), SQL_NTS, SQL_SCOPE_CURROW, SQL_NULLABLE));
	STR(rows(NULL), "");
	OK(SQLGetTypeInfoW(st, SQL_WVARCHAR));
	STR(rows(NULL), "VARCHAR|-9|255|'|'|length|1|1|3|NULL|0|NULL|VARCHAR|NULL|NULL|-9|NULL|NULL|NULL;"
		"UUID|-9|32|'|'|NULL|1|1|2|NULL|0|NULL|UUID|NULL|NULL|-9|NULL|NULL|NULL");
	OK(SQLGetTypeInfoW(st, SQL_ALL_TYPES));
	OK(SQLNumResultCols(st, &count));
	EQ(count, 19);
	SQLFreeStmt(st, SQL_CLOSE);
	OK(SQLGetTypeInfoW(st, SQL_GUID));
	STR(rows(NULL), "");
	OK(SQLProceduresW(st, none, 0, none, 0, none, 0));
	OK(SQLNumResultCols(st, &count));
	EQ(count, 8);
	EQ(SQLFetch(st), SQL_NO_DATA);
	OK(run("DROP VIEW odbc_view"));
	OK(run("DROP TABLE odbc_child"));
	OK(run("DROP TABLE odbc_parent"));
	close_all();
}

/* Every function that SQLGetInfo promises */
static void test_functions(void)
{
	static const char *const cases[][2] = {
		{"{fn ASCII('A')}", "65"}, {"{fn BIT_LENGTH('ab')}", NULL}, {"{fn CHAR(65)}", "A"},
		{"{fn CHAR_LENGTH('abc')}", "3"}, {"{fn CHARACTER_LENGTH('abc')}", "3"}, {"{fn CONCAT('a', 'b')}", "ab"},
		{"{fn INSERT('abcd', 2, 2, 'X')}", "aXd"}, {"{fn LCASE('AbC')}", "abc"}, {"{fn LEFT('abc', 2)}", "ab"},
		{"{fn LENGTH('abc')}", "3"}, {"{fn LOCATE('c', 'abc')}", "3"}, {"{fn LTRIM('  a')}", "a"},
		{"{fn OCTET_LENGTH('ab')}", NULL}, {"{fn POSITION('b' IN 'abc')}", "2"}, {"{fn REPEAT('ab', 2)}", "abab"},
		{"{fn REPLACE('abc', 'b', 'x')}", "axc"}, {"{fn RIGHT('abc', 2)}", "bc"}, {"{fn RTRIM('a  ')}", "a"},
		{"{fn CONCAT('a', {fn SPACE(2)})}", "a  "}, {"{fn SUBSTRING('abcd', 2, 2)}", "bc"}, {"{fn UCASE('abc')}", "ABC"},
		{"{fn ABS(-2)}", "2"}, {"{fn ACOS(1)}", "0"}, {"{fn ASIN(0)}", "0"}, {"{fn ATAN(0)}", "0"},
		{"{fn ATAN2(0, 1)}", "0"}, {"{fn CEILING(1.2)}", "2"}, {"{fn COS(0)}", "1"}, {"{fn COT(1)}", NULL},
		{"{fn DEGREES(0)}", "0"}, {"{fn EXP(0)}", "1"}, {"{fn FLOOR(1.8)}", "1"}, {"{fn LOG(1)}", "0"},
		{"{fn LOG10(100)}", "2"}, {"{fn MOD(7, 4)}", "3"}, {"{fn PI()}", NULL}, {"{fn POWER(2, 3)}", "8"},
		{"{fn RADIANS(0)}", "0"}, {"{fn RAND()}", NULL}, {"{fn ROUND(1.26, 1)}", "1.3"}, {"{fn SIGN(-4)}", "-1"},
		{"{fn SIN(0)}", "0"}, {"{fn SQRT(9)}", "3"}, {"{fn TAN(0)}", "0"}, {"{fn TRUNCATE(1.29, 1)}", "1.2"},
		{"{fn CURRENT_DATE()}", NULL}, {"{fn CURRENT_TIME}", NULL}, {"{fn CURRENT_TIMESTAMP}", NULL},
		{"{fn CURDATE()}", NULL}, {"{fn CURTIME()}", NULL}, {"{fn NOW()}", NULL},
		{"{fn DAYNAME({d '2024-02-29'})}", "Thursday"}, {"{fn DAYOFMONTH({d '2024-02-29'})}", "29"},
		{"{fn DAYOFWEEK({d '2024-02-29'})}", "5"}, {"{fn DAYOFYEAR({d '2024-02-29'})}", "60"},
		{"{fn EXTRACT(YEAR FROM {d '2024-02-29'})}", "2024"}, {"{fn HOUR({ts '2024-02-29 08:30:05'})}", "8"},
		{"{fn MINUTE({ts '2024-02-29 08:30:05'})}", "30"}, {"{fn MONTH({d '2024-02-29'})}", "2"},
		{"{fn MONTHNAME({d '2024-02-29'})}", "February"}, {"{fn QUARTER({d '2024-02-29'})}", "1"},
		{"{fn SECOND({ts '2024-02-29 08:30:05'})}", "5"}, {"{fn WEEK({d '2024-02-29'})}", NULL},
		{"{fn YEAR({d '2024-02-29'})}", "2024"}, {"{fn IFNULL(label, 'x')}", "seed"},
		{"{fn CONVERT('12', SQL_INTEGER)}", "12"}, {"{fn CONVERT(12, SQL_VARCHAR)}", "12"},
		{"{fn CONVERT('1.5', SQL_DOUBLE)}", "1.5"}, {"{fn CONVERT(1, SQL_BIT)}", "1"},
		{"{fn CONVERT('2024-02-29', SQL_TYPE_DATE)}", "2024-02-29"}, {"{fn CONVERT(12, SQL_BIGINT)}", "12"},
		{"{fn CONVERT(ID, SQL_WLONGVARCHAR)}", "1"}, {"{fn CONVERT('08:30:00', SQL_TYPE_TIME)}", "08:30:00"},
	};
	size_t i;
	char sql[300];

	if (!open_all("")) {
		return;
	}
	for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		const char *got;

		snprintf(sql, sizeof(sql), "SELECT %s FROM Types WHERE ID = 1", cases[i][0]);
		got = rows(sql);
		checks++;
		if (strncmp(got, "error", 5) == 0 || (cases[i][1] && strcmp(got, cases[i][1]) != 0)) {
			failed(__LINE__, "%s is \"%s\", expected \"%s\"", cases[i][0], got, cases[i][1] ? cases[i][1] : "(something)");
		}
	}
	/* joins and LIKE as SQLGetInfo has them */
	STR(rows("SELECT a.ID FROM {oj Types a LEFT OUTER JOIN Types b ON a.ID = b.small} WHERE a.ID = 1"), "1");
	STR(rows("SELECT ID FROM Types WHERE label LIKE 'see_' AND label NOT LIKE 'see!_' {escape '!'}"), "1");
	STR(rows("SELECT ID FROM Types WHERE EXISTS (SELECT ID FROM Types WHERE ID = 1) AND ID IN (SELECT ID FROM Types) AND ID = 1"), "1");
	close_all();
}

/* ------------------------------------------------------------------------ */
/* Describing before executing, attributes, errors                          */
/* ------------------------------------------------------------------------ */

static void test_statements(void)
{
	SQLSMALLINT n, type;
	SQLWCHAR name[40];
	SQLULEN size;
	SQLHDESC desc, ard;
	SQLINTEGER id = 0;
	SQLLEN ind = 0, number;

	if (!open_all("MaxVarchar=333;")) {
		return;
	}
	FAILS("HY010", SQLExecute(st));
	FAILS("24000", SQLCloseCursor(st));
	OK(SQLPrepareW(st, W("SELECT ID, label, {fn UCASE(label)} AS up FROM Types"), SQL_NTS));
	OK(SQLNumResultCols(st, &n));
	EQ(n, 3);
	OK(SQLDescribeColW(st, 2, name, 40, &n, &type, &size, NULL, NULL));
	EQ(size, 255);
	OK(SQLDescribeColW(st, 3, name, 40, &n, &type, &size, NULL, NULL));
	EQ(size, 333); /* cannot be traced to a field */
	OK(SQLExecute(st));
	OK(SQLFetch(st));
	STR(get(3), "SEED");
	SQLFreeStmt(st, SQL_CLOSE);
	OK(SQLPrepareW(st, W("SELECT ID FROM Types WHERE ID = ?"), SQL_NTS));
	FAILS("HY010", SQLNumResultCols(st, &n));
	OK(SQLPrepareW(st, W("SELECT nope FROM Types"), SQL_NTS));
	FAILS("42S22", SQLNumResultCols(st, &n));
	OK(run("SELECT * FROM (SELECT ID FROM Types WHERE ID = 1) AS x WHERE 1 = 0"));
	OK(SQLNumResultCols(st, &n));
	EQ(n, 1);
	EQ(SQLFetch(st), SQL_NO_DATA);
	EQ(SQLMoreResults(st), SQL_NO_DATA);

	/* a descriptor shared by hand */
	OKD(SQLAllocHandle(SQL_HANDLE_DESC, dbc, &desc));
	OK(SQLSetStmtAttrW(st, SQL_ATTR_APP_ROW_DESC, desc, 0));
	OK_(SQL_HANDLE_DESC, desc, SQLSetDescRec(desc, 1, SQL_C_SLONG, 0, 4, 0, 0, &id, &ind, &ind));
	OK(run("SELECT ID FROM Types WHERE ID = 1"));
	OK(SQLFetch(st));
	EQ(id, 1);
	OK(SQLGetStmtAttrW(st, SQL_ATTR_APP_ROW_DESC, &ard, 0, NULL));
	CHECK(ard == desc);
	OK_(SQL_HANDLE_DESC, desc, SQLFreeHandle(SQL_HANDLE_DESC, desc));
	OK(SQLGetStmtAttrW(st, SQL_ATTR_APP_ROW_DESC, &ard, 0, NULL));
	CHECK(ard != desc);
	OK(SQLGetStmtAttrW(st, SQL_ATTR_IMP_ROW_DESC, &ard, 0, NULL));
	OK_(SQL_HANDLE_DESC, ard, SQLGetDescRecW(ard, 1, name, 40, &n, &type, NULL, &number, NULL, NULL, NULL));
	STR(U(name), "ID");
	EQ(type, SQL_INTEGER);
	EQ(SQLSetDescFieldW(ard, 1, SQL_DESC_TYPE, (SQLPOINTER)SQL_C_SLONG, 0), SQL_ERROR);
	STR(state_of(SQL_HANDLE_DESC, ard), "HY016");
	SQLFreeStmt(st, SQL_CLOSE);

	/* attributes that the driver cannot grant are changed, and say so */
	WARNS("01S02", SQLSetStmtAttrW(st, SQL_ATTR_CURSOR_TYPE, (SQLPOINTER)SQL_CURSOR_STATIC, 0));
	WARNS("01S02", SQLSetStmtAttrW(st, SQL_ATTR_QUERY_TIMEOUT, (SQLPOINTER)5, 0));
	OK(SQLGetStmtAttrW(st, SQL_ATTR_CURSOR_TYPE, &size, 0, NULL));
	EQ(size, SQL_CURSOR_FORWARD_ONLY);
	OK(SQLSetCursorNameW(st, W("mine"), SQL_NTS));
	OK(SQLGetCursorNameW(st, name, 40, &n));
	STR(U(name), "mine");
	OK(SQLSetStmtAttrW(st, SQL_ATTR_NOSCAN, (SQLPOINTER)SQL_NOSCAN_ON, 0));
	STR(rows("SELECT ID FROM \"Types\" WHERE ID = 1"), "1"); /* quotes are translated all the same */
	OK(SQLSetStmtAttrW(st, SQL_ATTR_NOSCAN, (SQLPOINTER)SQL_NOSCAN_OFF, 0));

	/* errors by class */
	FAILS("42S02", run("SELECT x FROM no_such_table"));
	FAILS("42000", run("SELEC ID FROM Types"));
	FAILS("42000", run("   "));
	FAILS("HYC00", run("SELECT ID FROM Types; DELETE FROM Types"));
	FAILS("21S01", run("INSERT INTO Types (ID, label) VALUES (5)"));
	FAILS("HY004", run("SELECT ID FROM Types WHERE label = 5"));
	table("odbc_dup", "id INT32 NOT NULL, PRIMARY KEY (id)");
	FAILS("42S01", run("CREATE TABLE odbc_dup (id INT32)"));
	OK(run("INSERT INTO odbc_dup VALUES (1)"));
	FAILS("23000", run("INSERT INTO odbc_dup VALUES (1)"));
	FAILS("23000", run("INSERT INTO odbc_dup VALUES (NULL)"));
	OK(run("DROP TABLE odbc_dup"));
	{
		SQLINTEGER native_code = 0;

		run("SELECT x FROM no_such_table");
		OK(SQLGetDiagFieldW(SQL_HANDLE_STMT, st, 1, SQL_DIAG_NATIVE, &native_code, 0, NULL));
		EQ(native_code, 1101);
		OK(SQLGetDiagFieldW(SQL_HANDLE_STMT, st, 0, SQL_DIAG_NUMBER, &native_code, 0, NULL));
		EQ(native_code, 1);
	}
	STR(rows("SELECT ID FROM Types WHERE ID = 1"), "1");
	close_all();
}

/* ------------------------------------------------------------------------ */
/* A server that fails; recordings written by hand                          */
/* ------------------------------------------------------------------------ */

static void test_lost(void)
{
	SQLUINTEGER dead = 9;
	SQLHSTMT other;
	time_t before;

	if (mode != REPLAY) {
		return;
	}
	/* hangs up in answer to a statement */
	if (!open_all("")) {
		return;
	}
	OKD(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &other));
	FAILS("08S01", run("SELECT ID FROM Types"));
	FAILS("08S01", run("SELECT ID FROM Types"));
	OKD(SQLGetConnectAttrW(dbc, SQL_ATTR_CONNECTION_DEAD, &dead, 0, NULL));
	EQ(dead, SQL_CD_TRUE);
	EQ(SQLExecDirectW(other, W("SELECT ID FROM Types"), SQL_NTS), SQL_ERROR);
	close_all();

	/* hangs up while nothing is asked: noticed without a request */
	if (!open_all("")) {
		return;
	}
	player_sleep(200);
	OKD(SQLGetConnectAttrW(dbc, SQL_ATTR_CONNECTION_DEAD, &dead, 0, NULL));
	EQ(dead, SQL_CD_TRUE);
	run("SELECT ID FROM Types");
	FAILS("08S01", run("SELECT ID FROM Types"));
	close_all();

	/* never answers a statement */
	if (!open_all("ReadTimeout=1;")) {
		return;
	}
	before = time(NULL);
	FAILS("08S01", run("SELECT ID FROM Types"));
	CHECK(time(NULL) - before <= 5);
	close_all();

	/* hangs up during a login, then never answers one */
	begin();
	EQ(open_dbc(dbc, ""), SQL_ERROR);
	STR(state_of(SQL_HANDLE_DBC, dbc), "08001");
	before = time(NULL);
	EQ(open_dbc(dbc, "ConnectTimeout=1;"), SQL_ERROR);
	STR(state_of(SQL_HANDLE_DBC, dbc), "08001");
	CHECK(time(NULL) - before <= 5);
	SQLFreeHandle(SQL_HANDLE_DBC, dbc);
	SQLFreeHandle(SQL_HANDLE_ENV, env);

	/* loses the connection in a transaction, and in the middle of a result */
	if (!open_all("PageSize=1;")) {
		return;
	}
	OK(run("SELECT ID FROM Types"));
	OK(SQLFetch(st));
	FAILS("08S01", SQLFetch(st));
	close_all();

	/* says that all is well, and that no row was inserted */
	if (!open_all("")) {
		return;
	}
	FAILS("HY000", run("INSERT INTO t VALUES (1)"));
	close_all();
}

static int tls_port(TlsKind kind)
{
	char file[1024];

	snprintf(file, sizeof(file), "%s/tls.txt", getenv("FOURD_ODBC_RECORDINGS") ? getenv("FOURD_ODBC_RECORDINGS") : RECORDINGS);
	return player_replay(file, kind);
}

static void test_tls(void)
{
	static const char *const modes[] = {"preferred", "required", "verify_ca", "verify_full"};
	/* rows: good, wrong name, expired; columns: the modes */
	static const bool expected[3][4] = {{1, 1, 1, 1}, {1, 1, 1, 0}, {1, 1, 0, 0}};
	int kind, m;
	char ca[600], settings[1000];

	if (mode != REPLAY) {
		return;
	}
	snprintf(ca, sizeof(ca), "%s/fourd-odbc-test-ca-%d.pem", getenv("TMPDIR") ? getenv("TMPDIR") : getenv("TEMP") ? getenv("TEMP") : "/tmp",
		tls_port(TLS_GOOD)); /* a number that no other test has now */
	player_stop();
	CHECK(player_write_ca(ca));
	begin();
	for (kind = 0; kind < 3; kind++) {
		for (m = 0; m < 4; m++) {
			SQLRETURN rc;

			if (kind == 2 && m == 0) {
				continue; /* "preferred" does not look at the certificate either */
			}
			port = tls_port((TlsKind)(TLS_GOOD + kind));
			snprintf(settings, sizeof(settings), "SSLMode=%s;SSLCA=%s;SSLHostname=localhost", modes[m], ca);
			rc = open_dbc(dbc, settings);
			checks++;
			if (SQL_SUCCEEDED(rc) != expected[kind][m]) {
				failed(__LINE__, "certificate %d with %s: %d %s", kind, modes[m], rc, message(SQL_HANDLE_DBC, dbc));
			}
			if (SQL_SUCCEEDED(rc)) {
				SQLDisconnect(dbc);
			} else {
				STR(state_of(SQL_HANDLE_DBC, dbc), "08001");
			}
			CHECK(player_stop());
		}
	}
	/* a name given by hand, and an authority nobody told us about */
	port = tls_port(TLS_WRONG_NAME);
	snprintf(settings, sizeof(settings), "SSLMode=verify_full;SSLCA=%s;SSLHostname=other.example", ca);
	OKD(open_dbc(dbc, settings));
	SQLDisconnect(dbc);
	CHECK(player_stop());
	port = tls_port(TLS_GOOD);
	EQ(open_dbc(dbc, "SSLMode=verify_full;SSLHostname=localhost"), SQL_ERROR);
	player_stop();
	SQLFreeHandle(SQL_HANDLE_DBC, dbc);
	SQLFreeHandle(SQL_HANDLE_ENV, env);
	remove(ca);
}

/* ------------------------------------------------------------------------ */

/* Not among the tests: thousands of queries, for a look at the memory. */
static void loop(int count)
{
	int i;

	if (!open_all("")) {
		return;
	}
	for (i = 0; i < count && !failures; i++) {
		bind_text(1, "seed");
		CHECK(strncmp(rows("SELECT ID, label, photo FROM Types WHERE label = ?"), "1|seed|89504E47", 15) == 0);
		SQLFreeStmt(st, SQL_RESET_PARAMS);
		if (i % 10 == 0) {
			run("SELECT nope FROM Types");
			SQLColumnsW(st, NULL, 0, NULL, 0, W("Types"), SQL_NTS, NULL, 0);
			SQLFreeStmt(st, SQL_CLOSE);
		}
		if (i % 100 == 99) { /* a new connection now and then */
			close_all();
			if (!open_all("")) {
				return;
			}
		}
	}
	close_all();
}

static const struct {
	const char *name;
	void (*run)(void);
	bool own_server; /* starts the player itself, or needs no recording */
} tests[] = {
	{"escapes", test_escapes, false}, {"handles", test_handles, false}, {"connect", test_connect, false},
	{"types", test_types, false}, {"objects", test_objects, false}, {"conversions", test_conversions, false},
	{"parameters", test_parameters, false}, {"late_data", test_late_data, false}, {"large", test_large, false},
	{"arrays", test_arrays, false}, {"transactions", test_transactions, false}, {"sql_transactions", test_sql_transactions, false},
	{"sql_end_tran", test_sql_end_tran, false},
	{"all_or_nothing", test_all_or_nothing, false}, {"catalog", test_catalog, false},
	{"functions", test_functions, false}, {"statements", test_statements, false}, {"lost", test_lost, false},
	{"tls", test_tls, true},
};
#define TEST_COUNT ((int)(sizeof(tests) / sizeof(tests[0])))

int main(int argc, char **argv)
{
	const char *names[TEST_COUNT];
	const char *folder = getenv("FOURD_ODBC_RECORDINGS") ? getenv("FOURD_ODBC_RECORDINGS") : RECORDINGS;
	int i, j, name_count = 0, bad = 0, loops = 0;
	static char host[200];

	for (i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--list") == 0) {
			for (j = 0; j < TEST_COUNT; j++) {
				puts(tests[j].name);
			}
			return 0;
		}
		if ((strcmp(argv[i], "--live") == 0 || strcmp(argv[i], "--record") == 0) && i + 1 < argc) {
			mode = strcmp(argv[i], "--live") == 0 ? LIVE : RECORD;
			snprintf(host, sizeof(host), "%s", argv[++i]);
			live_port = strchr(host, ':') ? atoi(strchr(host, ':') + 1) : 0;
			host[strcspn(host, ":")] = '\0';
			live_host = host;
		} else if (strcmp(argv[i], "--loop") == 0 && i + 1 < argc) {
			loops = atoi(argv[++i]);
		} else if (name_count < TEST_COUNT) {
			names[name_count++] = argv[i];
		}
	}
	
	if (loops) {
		port = live_port;
		loop(loops);
		printf("%d rounds, %d failures\n", loops, failures);
		return failures != 0;
	}
	for (i = 0; i < TEST_COUNT; i++) {
		char file[1100];
		bool wanted = name_count == 0;

		for (j = 0; j < name_count; j++) {
			wanted = wanted || strcmp(names[j], tests[i].name) == 0;
		}
		if (!wanted || (mode != REPLAY && (tests[i].run == test_lost || tests[i].run == test_tls))) {
			continue;
		}
		failures = checks = 0;
		snprintf(file, sizeof(file), "%s/%s.txt", folder, tests[i].name);
		if (!tests[i].own_server) {
			port = mode == LIVE ? live_port : mode == RECORD ? player_record(file, live_host, live_port) : player_replay(file, TLS_NONE);
			if (!port) {
				failures++;
			}
		}
		if (!failures) {
			tests[i].run();
			if (!tests[i].own_server && mode != LIVE && !player_stop()) {
				failures++;
			}
		}
		printf("%-14s %s (%d checks)\n", tests[i].name, failures ? "FAILED" : "ok", checks);
		fflush(stdout);
		bad += failures != 0;
	}
	return bad != 0;
}
