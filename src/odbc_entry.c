/*
 * fourd-odbc - the exported functions.
 *
 * Each one checks its handle, takes the connection's lock, clears the old
 * diagnostics, turns wide text into UTF-8, and calls the module that does the
 * work. Nothing in the driver calls these functions.
 *
 * Copyright (c) 2026 Keisuke Miyako
 * SPDX-License-Identifier: MIT
 */
#include "driver.h"

#ifdef _WIN32
# define ENTRY SQLRETURN SQL_API
#else
# define ENTRY __attribute__((visibility("default"))) SQLRETURN SQL_API
#endif

/* ------------------------------------------------------------------------ */
/* Entering and leaving                                                     */
/* ------------------------------------------------------------------------ */

static Dbc *enter_dbc(SQLHDBC handle)
{
	Dbc *dbc = handle_check(handle, SQL_HANDLE_DBC);

	if (dbc) {
		mutex_lock(&dbc->lock);
		diag_clear(&dbc->head);
	}
	return dbc;
}

static SQLRETURN leave_dbc(Dbc *dbc, SQLRETURN rc)
{
	dbc->head.result = rc;
	mutex_unlock(&dbc->lock);
	return rc;
}

static Stmt *enter_stmt(SQLHSTMT handle)
{
	Stmt *s = handle_check(handle, SQL_HANDLE_STMT);

	if (s) {
		mutex_lock(&s->dbc->lock);
		diag_clear(&s->head);
	}
	return s;
}

static SQLRETURN leave_stmt(Stmt *s, SQLRETURN rc)
{
	s->head.result = rc;
	mutex_unlock(&s->dbc->lock);
	return rc;
}

static Desc *enter_desc(SQLHDESC handle)
{
	Desc *desc = handle_check(handle, SQL_HANDLE_DESC);

	if (desc) {
		mutex_lock(&desc->dbc->lock);
		diag_clear(&desc->head);
	}
	return desc;
}

static SQLRETURN leave_desc(Desc *desc, SQLRETURN rc)
{
	desc->head.result = rc;
	mutex_unlock(&desc->dbc->lock);
	return rc;
}

#define ENTER_DBC(handle) \
	Dbc *dbc = enter_dbc(handle); \
	if (!dbc) { return SQL_INVALID_HANDLE; }
#define ENTER_STMT(handle) \
	Stmt *s = enter_stmt(handle); \
	if (!s) { return SQL_INVALID_HANDLE; }
#define ENTER_DESC(handle) \
	Desc *desc = enter_desc(handle); \
	if (!desc) { return SQL_INVALID_HANDLE; }
/* While a statement waits for SQLPutData nothing else may be done with it. */
#define NOT_WHILE_WAITING(s) \
	if ((s)->late_count) { \
		return leave_stmt(s, diag_add(&(s)->head, "HY010", 0, "The statement is waiting for parameter data")); \
	}

/* A wide argument as UTF-8, to be freed. False if the length is nonsense. */
static bool text_in(int width, const SQLWCHAR *text, SQLINTEGER length, char **out)
{
	*out = NULL;
	if (!text) {
		return true;
	}
	if (length < 0 && length != SQL_NTS) {
		return false;
	}
	*out = utf8_from_units(text, length == SQL_NTS ? units_length(text, width) : (size_t)length, width, NULL);
	return *out != NULL;
}

static SQLRETURN bad_length(Head *head)
{
	return diag_add(head, "HY090", 0, "Invalid string length");
}

/* A driver manager that does not say how wide its characters are shows it with
 * the first text it sends, which starts with an ASCII letter. */
static void find_width(Dbc *dbc, const SQLWCHAR *text, SQLSMALLINT length)
{
#ifdef _WIN32
	(void)dbc;
	(void)text;
	(void)length;
#else
	const unsigned char *bytes = (const unsigned char *)text;

	if (!dbc->width_is_known && text && (length == SQL_NTS || length > 1) && (bytes[0] || bytes[1])) {
		dbc->width = bytes[2] || bytes[3] ? 2 : 4;
		if (dbc->width == 4 && length == SQL_NTS && bytes[4] == 0 && bytes[5] == 0) {
			dbc->width = 2; /* one character */
		}
		dbc->env->width = dbc->width;
	}
#endif
}

static SQLRETURN put_short(Head *head, int width, const char *text, SQLWCHAR *buffer, SQLSMALLINT size, SQLSMALLINT *length)
{
	SQLLEN n = 0;
	SQLRETURN rc = put_text(head, width, text, buffer, size, &n, false);

	if (length) {
		*length = (SQLSMALLINT)(n > INT16_MAX ? INT16_MAX : n);
	}
	return rc;
}

/* ------------------------------------------------------------------------ */
/* Handles                                                                  */
/* ------------------------------------------------------------------------ */

ENTRY SQLAllocHandle(SQLSMALLINT type, SQLHANDLE input, SQLHANDLE *output)
{
	SQLRETURN rc;

	if (output) {
		*output = SQL_NULL_HANDLE;
	}
	switch (type) {
		case SQL_HANDLE_ENV:
			return output ? alloc_env(output) : SQL_ERROR;
		case SQL_HANDLE_DBC: {
			Env *env = handle_check(input, SQL_HANDLE_ENV);

			if (!env) {
				return SQL_INVALID_HANDLE;
			}
			mutex_lock(&env->lock);
			diag_clear(&env->head);
			rc = output ? alloc_dbc(env, output) : diag_add(&env->head, "HY009", 0, "The result is a null pointer");
			env->head.result = rc;
			mutex_unlock(&env->lock);
			return rc;
		}
		case SQL_HANDLE_STMT:
		case SQL_HANDLE_DESC: {
			ENTER_DBC(input);
			if (!output) {
				return leave_dbc(dbc, diag_add(&dbc->head, "HY009", 0, "The result is a null pointer"));
			}
			if (!dbc->server) {
				return leave_dbc(dbc, diag_add(&dbc->head, "08003", 0, "Not connected"));
			}
			return leave_dbc(dbc, type == SQL_HANDLE_STMT ? alloc_stmt(dbc, output) : alloc_desc(dbc, output));
		}
		default:
			return SQL_ERROR;
	}
}

static SQLRETURN drop_statement(SQLHSTMT handle)
{
	Dbc *dbc;
	ENTER_STMT(handle);

	dbc = s->dbc;
	free_stmt(s);
	mutex_unlock(&dbc->lock);
	return SQL_SUCCESS;
}

ENTRY SQLFreeHandle(SQLSMALLINT type, SQLHANDLE handle)
{
	switch (type) {
		case SQL_HANDLE_ENV: {
			Env *env = handle_check(handle, SQL_HANDLE_ENV);

			if (!env) {
				return SQL_INVALID_HANDLE;
			}
			diag_clear(&env->head);
			return free_env(env);
		}
		case SQL_HANDLE_DBC: {
			Dbc *dbc = handle_check(handle, SQL_HANDLE_DBC);

			if (!dbc) {
				return SQL_INVALID_HANDLE;
			}
			diag_clear(&dbc->head);
			return free_dbc(dbc);
		}
		case SQL_HANDLE_STMT:
			return drop_statement(handle);
		case SQL_HANDLE_DESC: {
			Dbc *dbc;
			ENTER_DESC(handle);

			if (!desc->explicitly_allocated) {
				return leave_desc(desc, diag_add(&desc->head, "HY017", 0, "The descriptor belongs to a statement"));
			}
			dbc = desc->dbc;
			free_desc(desc);
			mutex_unlock(&dbc->lock);
			return SQL_SUCCESS;
		}
		default:
			return SQL_INVALID_HANDLE;
	}
}

ENTRY SQLFreeStmt(SQLHSTMT handle, SQLUSMALLINT option)
{
	if (option == SQL_DROP) {
		return drop_statement(handle);
	}
	{
		ENTER_STMT(handle);
		switch (option) {
			case SQL_CLOSE: stmt_close(s); break;
			case SQL_UNBIND: s->ard->count ? desc_clear(s->ard) : (void)0; break;
			case SQL_RESET_PARAMS:
				desc_clear(s->apd);
				desc_clear(s->ipd);
				break;
			default:
				return leave_stmt(s, diag_add(&s->head, "HY092", 0, "Invalid option"));
		}
		return leave_stmt(s, SQL_SUCCESS);
	}
}

/* ------------------------------------------------------------------------ */
/* Environment and connection                                               */
/* ------------------------------------------------------------------------ */

ENTRY SQLSetEnvAttr(SQLHENV handle, SQLINTEGER attribute, SQLPOINTER value, SQLINTEGER length)
{
	Env *env = handle_check(handle, SQL_HANDLE_ENV);
	SQLINTEGER number = (SQLINTEGER)(intptr_t)value;
	SQLRETURN rc = SQL_SUCCESS;

	(void)length;
	if (!env) {
		return SQL_INVALID_HANDLE;
	}
	mutex_lock(&env->lock);
	diag_clear(&env->head);
	switch (attribute) {
		case SQL_ATTR_ODBC_VERSION:
			if (number != SQL_OV_ODBC2 && number != SQL_OV_ODBC3 && number != 380 && number != 400) {
				rc = diag_add(&env->head, "HY024", 0, "Unknown ODBC version");
			} else {
				env->odbc_version = number;
			}
			break;
		case SQL_ATTR_OUTPUT_NTS:
			rc = number == SQL_TRUE ? SQL_SUCCESS : diag_add(&env->head, "HYC00", 0, "Text is always terminated");
			break;
		case SQL_ATTR_CONNECTION_POOLING:
		case SQL_ATTR_CP_MATCH:
			break; /* the driver manager's business */
		default:
			rc = diag_add(&env->head, "HY092", 0, "Unknown environment attribute %d", (int)attribute);
	}
	env->head.result = rc;
	mutex_unlock(&env->lock);
	return rc;
}

ENTRY SQLGetEnvAttr(SQLHENV handle, SQLINTEGER attribute, SQLPOINTER value, SQLINTEGER size, SQLINTEGER *length)
{
	Env *env = handle_check(handle, SQL_HANDLE_ENV);
	SQLINTEGER number = 0;
	SQLRETURN rc = SQL_SUCCESS;

	(void)size;
	if (!env) {
		return SQL_INVALID_HANDLE;
	}
	mutex_lock(&env->lock);
	diag_clear(&env->head);
	switch (attribute) {
		case SQL_ATTR_ODBC_VERSION: number = env->odbc_version; break;
		case SQL_ATTR_OUTPUT_NTS: number = SQL_TRUE; break;
		case SQL_ATTR_CONNECTION_POOLING: number = (SQLINTEGER)SQL_CP_OFF; break;
		case SQL_ATTR_CP_MATCH: number = (SQLINTEGER)SQL_CP_STRICT_MATCH; break;
		default: rc = diag_add(&env->head, "HY092", 0, "Unknown environment attribute %d", (int)attribute);
	}
	if (rc == SQL_SUCCESS) {
		if (value) {
			memcpy(value, &number, sizeof(number));
		}
		if (length) {
			*length = sizeof(number);
		}
	}
	env->head.result = rc;
	mutex_unlock(&env->lock);
	return rc;
}

ENTRY SQLConnectW(SQLHDBC handle, SQLWCHAR *dsn, SQLSMALLINT dsn_length, SQLWCHAR *user, SQLSMALLINT user_length,
	SQLWCHAR *password, SQLSMALLINT password_length)
{
	char *d = NULL, *u = NULL, *p = NULL;
	SQLRETURN rc;
	ENTER_DBC(handle);

	if (dbc->server) {
		return leave_dbc(dbc, diag_add(&dbc->head, "08002", 0, "The connection is in use"));
	}
	find_width(dbc, dsn, dsn_length);
	if (!text_in(dbc->width, dsn, dsn_length, &d) || !text_in(dbc->width, user, user_length, &u)
			|| !text_in(dbc->width, password, password_length, &p)) {
		rc = bad_length(&dbc->head);
	} else {
		rc = connect_dsn(dbc, d, u, p);
	}
	if (p) {
		memset(p, 0, strlen(p));
	}
	free(d);
	free(u);
	free(p);
	return leave_dbc(dbc, rc);
}

ENTRY SQLDriverConnectW(SQLHDBC handle, SQLHWND window, SQLWCHAR *text, SQLSMALLINT text_length, SQLWCHAR *buffer,
	SQLSMALLINT size, SQLSMALLINT *length, SQLUSMALLINT completion)
{
	char *input = NULL;
	Str completed = {0};
	SQLRETURN rc, rc2;
	ENTER_DBC(handle);

	(void)window;
	if (dbc->server) {
		return leave_dbc(dbc, diag_add(&dbc->head, "08002", 0, "The connection is in use"));
	}
	find_width(dbc, text, text_length);
	if (!text_in(dbc->width, text, text_length, &input)) {
		return leave_dbc(dbc, bad_length(&dbc->head));
	}
	rc = connect_string(dbc, input ? input : "", completion, &completed);
	if (SQL_SUCCEEDED(rc)) {
		rc2 = put_short(&dbc->head, dbc->width, completed.data, buffer, buffer ? size : 0, length);
		rc = rc2 == SQL_SUCCESS ? rc : rc2;
	}
	if (input) {
		memset(input, 0, strlen(input));
	}
	if (completed.data) {
		memset(completed.data, 0, completed.length);
	}
	free(input);
	free(completed.data);
	return leave_dbc(dbc, rc);
}

ENTRY SQLDisconnect(SQLHDBC handle)
{
	ENTER_DBC(handle);
	return leave_dbc(dbc, disconnect(dbc));
}

ENTRY SQLEndTran(SQLSMALLINT type, SQLHANDLE handle, SQLSMALLINT completion)
{
	if (type == SQL_HANDLE_DBC) {
		ENTER_DBC(handle);
		return leave_dbc(dbc, end_transaction(dbc, completion));
	}
	if (type == SQL_HANDLE_ENV) {
		Env *env = handle_check(handle, SQL_HANDLE_ENV);
		SQLRETURN rc = SQL_SUCCESS;
		Dbc *dbc;

		if (!env) {
			return SQL_INVALID_HANDLE;
		}
		mutex_lock(&env->lock);
		diag_clear(&env->head);
		for (dbc = env->connections; dbc; dbc = dbc->next) {
			mutex_lock(&dbc->lock);
			if (dbc->server) {
				diag_clear(&dbc->head);
				if (!SQL_SUCCEEDED(end_transaction(dbc, completion))) {
					diag_move(&dbc->head, &env->head);
					rc = SQL_ERROR;
				}
			}
			mutex_unlock(&dbc->lock);
		}
		env->head.result = rc;
		mutex_unlock(&env->lock);
		return rc;
	}
	return SQL_INVALID_HANDLE;
}

ENTRY SQLSetConnectAttrW(SQLHDBC handle, SQLINTEGER attribute, SQLPOINTER value, SQLINTEGER length)
{
	ENTER_DBC(handle);
	return leave_dbc(dbc, dbc_set_attribute(dbc, attribute, value, length));
}

ENTRY SQLGetConnectAttrW(SQLHDBC handle, SQLINTEGER attribute, SQLPOINTER value, SQLINTEGER size, SQLINTEGER *length)
{
	ENTER_DBC(handle);
	return leave_dbc(dbc, dbc_get_attribute(dbc, attribute, value, size, length));
}

ENTRY SQLGetInfoW(SQLHDBC handle, SQLUSMALLINT type, SQLPOINTER value, SQLSMALLINT size, SQLSMALLINT *length)
{
	ENTER_DBC(handle);
	return leave_dbc(dbc, get_info(dbc, type, value, size, length));
}

ENTRY SQLGetFunctions(SQLHDBC handle, SQLUSMALLINT id, SQLUSMALLINT *supported)
{
	ENTER_DBC(handle);
	return leave_dbc(dbc, get_functions(dbc, id, supported));
}

ENTRY SQLNativeSqlW(SQLHDBC handle, SQLWCHAR *text, SQLINTEGER text_length, SQLWCHAR *buffer, SQLINTEGER size, SQLINTEGER *length)
{
	const char *state = "42000";
	char error[160] = "", *sql, *native;
	SQLLEN n = 0;
	SQLRETURN rc;
	ENTER_DBC(handle);

	if (!text) {
		return leave_dbc(dbc, diag_add(&dbc->head, "HY009", 0, "The statement is a null pointer"));
	}
	if (!text_in(dbc->width, text, text_length, &sql)) {
		return leave_dbc(dbc, bad_length(&dbc->head));
	}
	native = translate_sql(sql, true, !dbc->server || dbc->settings.translate_quotes, &state, error);
	free(sql);
	if (!native) {
		return leave_dbc(dbc, diag_add(&dbc->head, state, 0, "%s", error));
	}
	rc = put_text(&dbc->head, dbc->width, native, buffer, buffer ? size : 0, &n, false);
	free(native);
	if (length) {
		*length = (SQLINTEGER)n;
	}
	return leave_dbc(dbc, rc);
}

/* ------------------------------------------------------------------------ */
/* Statements                                                               */
/* ------------------------------------------------------------------------ */

static SQLRETURN prepare(Stmt *s, SQLWCHAR *text, SQLINTEGER length)
{
	SQLRETURN rc;
	char *sql;

	if (!text) {
		return diag_add(&s->head, "HY009", 0, "The statement is a null pointer");
	}
	if (!text_in(s->dbc->width, text, length, &sql)) {
		return bad_length(&s->head);
	}
	rc = stmt_prepare(s, sql);
	free(sql);
	return rc;
}

ENTRY SQLPrepareW(SQLHSTMT handle, SQLWCHAR *text, SQLINTEGER length)
{
	ENTER_STMT(handle);
	NOT_WHILE_WAITING(s);
	return leave_stmt(s, prepare(s, text, length));
}

ENTRY SQLExecute(SQLHSTMT handle)
{
	ENTER_STMT(handle);
	NOT_WHILE_WAITING(s);
	if (!s->prepared) {
		return leave_stmt(s, diag_add(&s->head, "HY010", 0, "No statement has been prepared"));
	}
	return leave_stmt(s, stmt_execute(s));
}

ENTRY SQLExecDirectW(SQLHSTMT handle, SQLWCHAR *text, SQLINTEGER length)
{
	SQLRETURN rc;
	ENTER_STMT(handle);
	NOT_WHILE_WAITING(s);
	rc = prepare(s, text, length);
	if (SQL_SUCCEEDED(rc)) {
		s->prepared = false;
		rc = stmt_execute(s);
	}
	return leave_stmt(s, rc);
}

ENTRY SQLNumParams(SQLHSTMT handle, SQLSMALLINT *count)
{
	ENTER_STMT(handle);
	NOT_WHILE_WAITING(s);
	if (!s->sql) {
		return leave_stmt(s, diag_add(&s->head, "HY010", 0, "No statement has been prepared"));
	}
	if (count) {
		*count = (SQLSMALLINT)s->marks.count;
	}
	return leave_stmt(s, SQL_SUCCESS);
}

ENTRY SQLBindParameter(SQLHSTMT handle, SQLUSMALLINT number, SQLSMALLINT io, SQLSMALLINT c_type, SQLSMALLINT sql_type,
	SQLULEN size, SQLSMALLINT digits, SQLPOINTER data, SQLLEN buffer_length, SQLLEN *indicator)
{
	ENTER_STMT(handle);
	NOT_WHILE_WAITING(s);
	return leave_stmt(s, stmt_bind_parameter(s, number, io, c_type, sql_type, size, digits, data, buffer_length, indicator));
}

ENTRY SQLParamData(SQLHSTMT handle, SQLPOINTER *token)
{
	ENTER_STMT(handle);
	return leave_stmt(s, stmt_param_data(s, token));
}

ENTRY SQLPutData(SQLHSTMT handle, SQLPOINTER data, SQLLEN length)
{
	ENTER_STMT(handle);
	return leave_stmt(s, stmt_put_data(s, data, length));
}

/* 4D has no way to interrupt a statement, so this ends a wait for SQLPutData.
 * From another thread it must not wait for the statement that it is to stop. */
ENTRY SQLCancel(SQLHSTMT handle)
{
	Stmt *s = handle_check(handle, SQL_HANDLE_STMT);
	Dbc *dbc;

	if (!s) {
		return SQL_INVALID_HANDLE;
	}
	dbc = s->dbc;
	if (!mutex_trylock(&dbc->lock)) {
		return SQL_ERROR; /* the diagnostics belong to the running call */
	}
	diag_clear(&s->head);
	stmt_cancel_late(s);
	return leave_stmt(s, SQL_SUCCESS);
}

ENTRY SQLRowCount(SQLHSTMT handle, SQLLEN *count)
{
	ENTER_STMT(handle);
	NOT_WHILE_WAITING(s);
	if (!count) {
		return leave_stmt(s, diag_add(&s->head, "HY009", 0, "The result is a null pointer"));
	}
	*count = s->row_count;
	return leave_stmt(s, SQL_SUCCESS);
}

ENTRY SQLNumResultCols(SQLHSTMT handle, SQLSMALLINT *count)
{
	SQLRETURN rc;
	ENTER_STMT(handle);
	NOT_WHILE_WAITING(s);
	rc = stmt_describe(s);
	if (SQL_SUCCEEDED(rc) && count) {
		*count = (SQLSMALLINT)s->ird->count;
	}
	return leave_stmt(s, rc);
}

ENTRY SQLDescribeColW(SQLHSTMT handle, SQLUSMALLINT column, SQLWCHAR *name, SQLSMALLINT size, SQLSMALLINT *length,
	SQLSMALLINT *type, SQLULEN *column_size, SQLSMALLINT *digits, SQLSMALLINT *nullable)
{
	const DescRec *rec;
	SQLRETURN rc;
	ENTER_STMT(handle);
	NOT_WHILE_WAITING(s);
	rc = stmt_describe(s);
	if (!SQL_SUCCEEDED(rc)) {
		return leave_stmt(s, rc);
	}
	if (s->ird->count == 0) {
		return leave_stmt(s, diag_add(&s->head, "07005", 0, "The statement returns no columns"));
	}
	if (column < 1 || column > s->ird->count) {
		return leave_stmt(s, diag_add(&s->head, "07009", 0, "Invalid column number"));
	}
	stmt_find_lengths(s);
	rec = &s->ird->rec[column - 1];
	rc = put_short(&s->head, s->dbc->width, rec->name, name, name ? size : 0, length);
	if (type) {
		*type = visible_type(s->dbc, rec->concise_type);
	}
	if (column_size) {
		*column_size = rec->length;
	}
	if (digits) {
		*digits = rec->scale;
	}
	if (nullable) {
		*nullable = rec->nullable;
	}
	return leave_stmt(s, rc);
}

/* The last parameter is SQLLEN * in one header and SQLPOINTER in another. */
#if defined(_WIN32) && !defined(_WIN64)
ENTRY SQLColAttributeW(SQLHSTMT handle, SQLUSMALLINT column, SQLUSMALLINT field, SQLPOINTER text, SQLSMALLINT size,
	SQLSMALLINT *length, SQLPOINTER number)
#else
ENTRY SQLColAttributeW(SQLHSTMT handle, SQLUSMALLINT column, SQLUSMALLINT field, SQLPOINTER text, SQLSMALLINT size,
	SQLSMALLINT *length, SQLLEN *number)
#endif
{
	ENTER_STMT(handle);
	NOT_WHILE_WAITING(s);
	return leave_stmt(s, stmt_column_attribute(s, column, field, text, size, length, number));
}

ENTRY SQLBindCol(SQLHSTMT handle, SQLUSMALLINT number, SQLSMALLINT c_type, SQLPOINTER data, SQLLEN size, SQLLEN *indicator)
{
	ENTER_STMT(handle);
	NOT_WHILE_WAITING(s);
	return leave_stmt(s, stmt_bind_column(s, number, c_type, data, size, indicator));
}

ENTRY SQLFetch(SQLHSTMT handle)
{
	ENTER_STMT(handle);
	NOT_WHILE_WAITING(s);
	return leave_stmt(s, stmt_fetch(s));
}

ENTRY SQLFetchScroll(SQLHSTMT handle, SQLSMALLINT orientation, SQLLEN offset)
{
	ENTER_STMT(handle);
	(void)offset;
	NOT_WHILE_WAITING(s);
	if (orientation != SQL_FETCH_NEXT) {
		return leave_stmt(s, diag_add(&s->head, "HY106", 0, "Cursors move forward only"));
	}
	return leave_stmt(s, stmt_fetch(s));
}

ENTRY SQLGetData(SQLHSTMT handle, SQLUSMALLINT number, SQLSMALLINT c_type, SQLPOINTER data, SQLLEN size, SQLLEN *indicator)
{
	ENTER_STMT(handle);
	NOT_WHILE_WAITING(s);
	return leave_stmt(s, stmt_get_data(s, number, c_type, data, size, indicator));
}

ENTRY SQLMoreResults(SQLHSTMT handle)
{
	ENTER_STMT(handle);
	NOT_WHILE_WAITING(s);
	stmt_close(s);
	return leave_stmt(s, SQL_NO_DATA);
}

ENTRY SQLCloseCursor(SQLHSTMT handle)
{
	ENTER_STMT(handle);
	NOT_WHILE_WAITING(s);
	if (!s->cursor_open) {
		return leave_stmt(s, diag_add(&s->head, "24000", 0, "There is no open cursor"));
	}
	stmt_close(s);
	return leave_stmt(s, SQL_SUCCESS);
}

ENTRY SQLGetCursorNameW(SQLHSTMT handle, SQLWCHAR *buffer, SQLSMALLINT size, SQLSMALLINT *length)
{
	ENTER_STMT(handle);
	return leave_stmt(s, put_short(&s->head, s->dbc->width, s->cursor_name, buffer, buffer ? size : 0, length));
}

ENTRY SQLSetCursorNameW(SQLHSTMT handle, SQLWCHAR *text, SQLSMALLINT length)
{
	char *name;
	const Stmt *other;
	ENTER_STMT(handle);

	NOT_WHILE_WAITING(s);
	if (s->cursor_open) {
		return leave_stmt(s, diag_add(&s->head, "24000", 0, "The cursor is open"));
	}
	if (!text || !text_in(s->dbc->width, text, length, &name)) {
		return leave_stmt(s, text ? bad_length(&s->head) : diag_add(&s->head, "HY009", 0, "The name is a null pointer"));
	}
	if (!*name || strlen(name) > 128 || ascii_ncasecmp(name, "SQL_CUR", 7) == 0 || ascii_ncasecmp(name, "SQLCUR", 6) == 0) {
		free(name);
		return leave_stmt(s, diag_add(&s->head, "34000", 0, "Invalid cursor name"));
	}
	for (other = s->dbc->statements; other; other = other->next) {
		if (other != s && strcmp(other->cursor_name, name) == 0) {
			free(name);
			return leave_stmt(s, diag_add(&s->head, "3C000", 0, "The cursor name is in use"));
		}
	}
	free(s->cursor_name);
	s->cursor_name = name;
	return leave_stmt(s, SQL_SUCCESS);
}

ENTRY SQLSetStmtAttrW(SQLHSTMT handle, SQLINTEGER attribute, SQLPOINTER value, SQLINTEGER length)
{
	ENTER_STMT(handle);
	(void)length;
	return leave_stmt(s, stmt_set_attribute(s, attribute, value));
}

ENTRY SQLGetStmtAttrW(SQLHSTMT handle, SQLINTEGER attribute, SQLPOINTER value, SQLINTEGER size, SQLINTEGER *length)
{
	ENTER_STMT(handle);
	(void)size;
	return leave_stmt(s, stmt_get_attribute(s, attribute, value, length));
}

/* ------------------------------------------------------------------------ */
/* Catalogue                                                                */
/* ------------------------------------------------------------------------ */

typedef struct {
	char *text[4];
} Names;

/* Reads the arguments of a catalogue function; pairs of text and length. */
static SQLRETURN names_in(Stmt *s, Names *names, int count, SQLWCHAR *const *text, const SQLSMALLINT *length)
{
	int i;

	memset(names, 0, sizeof(*names));
	if (s->cursor_open) {
		return diag_add(&s->head, "24000", 0, "The statement still has an open cursor");
	}
	for (i = 0; i < count; i++) {
		if (!text_in(s->dbc->width, text[i], length[i], &names->text[i])) {
			return bad_length(&s->head);
		}
	}
	return SQL_SUCCESS;
}

static SQLRETURN names_out(Stmt *s, Names *names, SQLRETURN rc)
{
	int i;

	for (i = 0; i < 4; i++) {
		free(names->text[i]);
	}
	return leave_stmt(s, rc);
}

#define CATALOG(count, texts, lengths, call) do { \
		SQLWCHAR *const text_list[] = texts; \
		const SQLSMALLINT length_list[] = lengths; \
		Names names; \
		SQLRETURN rc; \
		ENTER_STMT(handle); \
		NOT_WHILE_WAITING(s); \
		rc = names_in(s, &names, count, text_list, length_list); \
		return names_out(s, &names, SQL_SUCCEEDED(rc) ? (call) : rc); \
	} while (0)
#define LIST(...) {__VA_ARGS__}
#define N(i) names.text[i]

ENTRY SQLTablesW(SQLHSTMT handle, SQLWCHAR *catalog, SQLSMALLINT catalog_length, SQLWCHAR *schema, SQLSMALLINT schema_length,
	SQLWCHAR *table, SQLSMALLINT table_length, SQLWCHAR *types, SQLSMALLINT types_length)
{
	CATALOG(4, LIST(catalog, schema, table, types), LIST(catalog_length, schema_length, table_length, types_length),
		catalog_tables(s, N(0), N(1), N(2), N(3)));
}

ENTRY SQLColumnsW(SQLHSTMT handle, SQLWCHAR *catalog, SQLSMALLINT catalog_length, SQLWCHAR *schema, SQLSMALLINT schema_length,
	SQLWCHAR *table, SQLSMALLINT table_length, SQLWCHAR *column, SQLSMALLINT column_length)
{
	(void)catalog;
	(void)catalog_length;
	(void)schema;
	(void)schema_length;
	CATALOG(2, LIST(table, column), LIST(table_length, column_length), catalog_columns(s, N(0), N(1)));
}

ENTRY SQLPrimaryKeysW(SQLHSTMT handle, SQLWCHAR *catalog, SQLSMALLINT catalog_length, SQLWCHAR *schema,
	SQLSMALLINT schema_length, SQLWCHAR *table, SQLSMALLINT table_length)
{
	(void)catalog;
	(void)catalog_length;
	(void)schema;
	(void)schema_length;
	CATALOG(1, LIST(table), LIST(table_length), catalog_primary_keys(s, N(0)));
}

ENTRY SQLForeignKeysW(SQLHSTMT handle, SQLWCHAR *pk_catalog, SQLSMALLINT pk_catalog_length, SQLWCHAR *pk_schema,
	SQLSMALLINT pk_schema_length, SQLWCHAR *pk_table, SQLSMALLINT pk_table_length, SQLWCHAR *fk_catalog,
	SQLSMALLINT fk_catalog_length, SQLWCHAR *fk_schema, SQLSMALLINT fk_schema_length, SQLWCHAR *fk_table, SQLSMALLINT fk_table_length)
{
	(void)pk_catalog;
	(void)pk_catalog_length;
	(void)pk_schema;
	(void)pk_schema_length;
	(void)fk_catalog;
	(void)fk_catalog_length;
	(void)fk_schema;
	(void)fk_schema_length;
	/* An empty name is a missing one: some programs send both. */
	CATALOG(2, LIST(pk_table, fk_table), LIST(pk_table_length, fk_table_length),
		catalog_foreign_keys(s, N(0) && *N(0) ? N(0) : NULL, N(1) && *N(1) ? N(1) : NULL));
}

ENTRY SQLStatisticsW(SQLHSTMT handle, SQLWCHAR *catalog, SQLSMALLINT catalog_length, SQLWCHAR *schema,
	SQLSMALLINT schema_length, SQLWCHAR *table, SQLSMALLINT table_length, SQLUSMALLINT unique, SQLUSMALLINT accuracy)
{
	(void)catalog;
	(void)catalog_length;
	(void)schema;
	(void)schema_length;
	(void)accuracy;
	CATALOG(1, LIST(table), LIST(table_length), catalog_statistics(s, N(0), unique == SQL_INDEX_UNIQUE));
}

ENTRY SQLSpecialColumnsW(SQLHSTMT handle, SQLUSMALLINT kind, SQLWCHAR *catalog, SQLSMALLINT catalog_length, SQLWCHAR *schema,
	SQLSMALLINT schema_length, SQLWCHAR *table, SQLSMALLINT table_length, SQLUSMALLINT scope, SQLUSMALLINT nullable)
{
	(void)catalog;
	(void)catalog_length;
	(void)schema;
	(void)schema_length;
	(void)scope;
	CATALOG(1, LIST(table), LIST(table_length), catalog_special_columns(s, kind, N(0), nullable));
}

ENTRY SQLGetTypeInfoW(SQLHSTMT handle, SQLSMALLINT type)
{
	ENTER_STMT(handle);
	NOT_WHILE_WAITING(s);
	if (s->cursor_open) {
		return leave_stmt(s, diag_add(&s->head, "24000", 0, "The statement still has an open cursor"));
	}
	return leave_stmt(s, catalog_type_info(s, type));
}

static SQLRETURN empty(SQLHSTMT handle, EmptyKind kind)
{
	ENTER_STMT(handle);
	NOT_WHILE_WAITING(s);
	if (s->cursor_open) {
		return leave_stmt(s, diag_add(&s->head, "24000", 0, "The statement still has an open cursor"));
	}
	return leave_stmt(s, catalog_empty(s, kind));
}

ENTRY SQLProceduresW(SQLHSTMT handle, SQLWCHAR *a, SQLSMALLINT la, SQLWCHAR *b, SQLSMALLINT lb, SQLWCHAR *c, SQLSMALLINT lc)
{
	(void)a; (void)la; (void)b; (void)lb; (void)c; (void)lc;
	return empty(handle, EMPTY_PROCEDURES);
}

ENTRY SQLProcedureColumnsW(SQLHSTMT handle, SQLWCHAR *a, SQLSMALLINT la, SQLWCHAR *b, SQLSMALLINT lb, SQLWCHAR *c, SQLSMALLINT lc,
	SQLWCHAR *d, SQLSMALLINT ld)
{
	(void)a; (void)la; (void)b; (void)lb; (void)c; (void)lc; (void)d; (void)ld;
	return empty(handle, EMPTY_PROCEDURE_COLUMNS);
}

ENTRY SQLTablePrivilegesW(SQLHSTMT handle, SQLWCHAR *a, SQLSMALLINT la, SQLWCHAR *b, SQLSMALLINT lb, SQLWCHAR *c, SQLSMALLINT lc)
{
	(void)a; (void)la; (void)b; (void)lb; (void)c; (void)lc;
	return empty(handle, EMPTY_TABLE_PRIVILEGES);
}

ENTRY SQLColumnPrivilegesW(SQLHSTMT handle, SQLWCHAR *a, SQLSMALLINT la, SQLWCHAR *b, SQLSMALLINT lb, SQLWCHAR *c, SQLSMALLINT lc,
	SQLWCHAR *d, SQLSMALLINT ld)
{
	(void)a; (void)la; (void)b; (void)lb; (void)c; (void)lc; (void)d; (void)ld;
	return empty(handle, EMPTY_COLUMN_PRIVILEGES);
}

/* ------------------------------------------------------------------------ */
/* Diagnostics; these leave the diagnostics alone                           */
/* ------------------------------------------------------------------------ */

static Mutex *lock_of(Head *head)
{
	switch (head->type) {
		case SQL_HANDLE_ENV: return &((Env *)head)->lock;
		case SQL_HANDLE_DBC: return &((Dbc *)head)->lock;
		case SQL_HANDLE_STMT: return &((Stmt *)head)->dbc->lock;
		default: return &((Desc *)head)->dbc->lock;
	}
}

ENTRY SQLGetDiagRecW(SQLSMALLINT type, SQLHANDLE handle, SQLSMALLINT number, SQLWCHAR *state, SQLINTEGER *native,
	SQLWCHAR *buffer, SQLSMALLINT size, SQLSMALLINT *length)
{
	Head *head = handle_any(type, handle);
	SQLRETURN rc = SQL_NO_DATA;

	if (!head) {
		return SQL_INVALID_HANDLE;
	}
	if (number < 1 || size < 0) {
		return SQL_ERROR;
	}
	mutex_lock(lock_of(head));
	if (number <= head->diag_count) {
		const DiagRec *rec = &head->diag[number - 1];
		int width = head_width(head);

		if (state) {
			put_text(NULL, width, rec->sqlstate, state, 6, NULL, false);
		}
		if (native) {
			*native = rec->native;
		}
		rc = put_short(NULL, width, rec->message, buffer, buffer ? size : 0, length);
	}
	mutex_unlock(lock_of(head));
	return rc;
}

static const char *function_of(const char *sql, SQLINTEGER *code)
{
	static const struct { const char *first, *second, *name; SQLINTEGER code; } list[] = {
		{"SELECT", NULL, "SELECT CURSOR", SQL_DIAG_SELECT_CURSOR}, {"INSERT", NULL, "INSERT", SQL_DIAG_INSERT},
		{"UPDATE", NULL, "UPDATE WHERE", SQL_DIAG_UPDATE_WHERE}, {"DELETE", NULL, "DELETE WHERE", SQL_DIAG_DELETE_WHERE},
		{"CREATE", "TABLE", "CREATE TABLE", SQL_DIAG_CREATE_TABLE}, {"CREATE", "VIEW", "CREATE VIEW", SQL_DIAG_CREATE_VIEW},
		{"CREATE", "INDEX", "CREATE INDEX", SQL_DIAG_CREATE_INDEX}, {"DROP", "TABLE", "DROP TABLE", SQL_DIAG_DROP_TABLE},
		{"DROP", "VIEW", "DROP VIEW", SQL_DIAG_DROP_VIEW}, {"DROP", "INDEX", "DROP INDEX", SQL_DIAG_DROP_INDEX},
		{"ALTER", "TABLE", "ALTER TABLE", SQL_DIAG_ALTER_TABLE},
	};
	Tokens t = sql ? tokenize(sql) : (Tokens){NULL, 0};
	const char *name = "";
	size_t i;

	*code = SQL_DIAG_UNKNOWN_STATEMENT;
	for (i = 0; i < sizeof(list) / sizeof(list[0]); i++) {
		if (t.count && token_is(sql, &t.items[0], list[i].first)
				&& (!list[i].second || (t.count > 1 && token_is(sql, &t.items[1], list[i].second)))) {
			name = list[i].name;
			*code = list[i].code;
			break;
		}
	}
	free(t.items);
	return name;
}

ENTRY SQLGetDiagFieldW(SQLSMALLINT type, SQLHANDLE handle, SQLSMALLINT number, SQLSMALLINT field, SQLPOINTER value,
	SQLSMALLINT size, SQLSMALLINT *length)
{
	Head *head = handle_any(type, handle);
	const Stmt *s = type == SQL_HANDLE_STMT ? (const Stmt *)head : NULL;
	const Dbc *dbc;
	const DiagRec *rec;
	const char *text = NULL;
	SQLINTEGER code = 0;
	SQLRETURN rc = SQL_SUCCESS;
	SQLLEN n = 0;

	if (!head) {
		return SQL_INVALID_HANDLE;
	}
	mutex_lock(lock_of(head));
#define PUT(ctype, x) do { ctype out = (ctype)(x); if (value) { memcpy(value, &out, sizeof(out)); } goto done; } while (0)
	switch (field) {
		case SQL_DIAG_NUMBER: PUT(SQLINTEGER, head->diag_count);
		case SQL_DIAG_RETURNCODE: PUT(SQLRETURN, head->result);
		case SQL_DIAG_ROW_COUNT:
		case SQL_DIAG_CURSOR_ROW_COUNT:
			if (!s) {
				rc = SQL_ERROR;
				goto done;
			}
			PUT(SQLLEN, s->row_count);
		case SQL_DIAG_DYNAMIC_FUNCTION:
		case SQL_DIAG_DYNAMIC_FUNCTION_CODE:
			if (!s) {
				rc = SQL_ERROR;
				goto done;
			}
			text = function_of(s->sql, &code);
			if (field == SQL_DIAG_DYNAMIC_FUNCTION_CODE) {
				PUT(SQLINTEGER, code);
			}
			goto text;
		default: break;
	}
	if (number < 1) {
		rc = SQL_ERROR;
		goto done;
	}
	if (number > head->diag_count) {
		rc = SQL_NO_DATA;
		goto done;
	}
	rec = &head->diag[number - 1];
	dbc = type == SQL_HANDLE_DBC ? (const Dbc *)head : s ? s->dbc : type == SQL_HANDLE_DESC ? ((const Desc *)head)->dbc : NULL;
	switch (field) {
		case SQL_DIAG_SQLSTATE: text = rec->sqlstate; break;
		case SQL_DIAG_NATIVE: PUT(SQLINTEGER, rec->native);
		case SQL_DIAG_MESSAGE_TEXT: text = rec->message; break;
		case SQL_DIAG_ROW_NUMBER: PUT(SQLLEN, rec->row);
		case SQL_DIAG_COLUMN_NUMBER: PUT(SQLINTEGER, rec->column);
		case SQL_DIAG_CLASS_ORIGIN: text = strncmp(rec->sqlstate, "IM", 2) == 0 ? "ODBC 3.0" : "ISO 9075"; break;
		case SQL_DIAG_SUBCLASS_ORIGIN:
			text = strncmp(rec->sqlstate, "IM", 2) == 0 || strncmp(rec->sqlstate, "HY", 2) == 0
				|| strcmp(rec->sqlstate, "01S00") == 0 || strcmp(rec->sqlstate, "01S02") == 0
				|| strcmp(rec->sqlstate, "01S07") == 0 || strcmp(rec->sqlstate, "07S01") == 0
				|| strncmp(rec->sqlstate, "42S", 3) == 0 || strcmp(rec->sqlstate, "08S01") == 0 ? "ODBC 3.0" : "ISO 9075";
			break;
		case SQL_DIAG_CONNECTION_NAME: text = ""; break;
		case SQL_DIAG_SERVER_NAME: text = dbc && dbc->settings.server ? dbc->settings.server : ""; break;
		default:
			rc = SQL_ERROR;
			goto done;
	}
text:
	rc = put_text(NULL, head_width(head), text, value, value ? size : 0, &n, true);
	if (length) {
		*length = (SQLSMALLINT)n;
	}
done:
#undef PUT
	mutex_unlock(lock_of(head));
	return rc;
}

/* ------------------------------------------------------------------------ */
/* Descriptors                                                              */
/* ------------------------------------------------------------------------ */

ENTRY SQLGetDescFieldW(SQLHDESC handle, SQLSMALLINT number, SQLSMALLINT field, SQLPOINTER value, SQLINTEGER size, SQLINTEGER *length)
{
	ENTER_DESC(handle);
	return leave_desc(desc, desc_get_field(desc, number, field, value, size, length));
}

ENTRY SQLSetDescFieldW(SQLHDESC handle, SQLSMALLINT number, SQLSMALLINT field, SQLPOINTER value, SQLINTEGER length)
{
	ENTER_DESC(handle);
	return leave_desc(desc, desc_set_field(desc, number, field, value, length));
}

ENTRY SQLGetDescRecW(SQLHDESC handle, SQLSMALLINT number, SQLWCHAR *name, SQLSMALLINT size, SQLSMALLINT *length, SQLSMALLINT *type,
	SQLSMALLINT *subtype, SQLLEN *octet_length, SQLSMALLINT *precision, SQLSMALLINT *scale, SQLSMALLINT *nullable)
{
	SQLSMALLINT ignored;
	SQLRETURN rc;
	ENTER_DESC(handle);

	rc = desc_get_field(desc, number, SQL_DESC_TYPE, type ? type : &ignored, 0, NULL);
	if (rc == SQL_SUCCESS) {
		desc_get_field(desc, number, SQL_DESC_DATETIME_INTERVAL_CODE, subtype, 0, NULL);
		desc_get_field(desc, number, SQL_DESC_OCTET_LENGTH, octet_length, 0, NULL);
		desc_get_field(desc, number, SQL_DESC_PRECISION, precision, 0, NULL);
		desc_get_field(desc, number, SQL_DESC_SCALE, scale, 0, NULL);
		desc_get_field(desc, number, SQL_DESC_NULLABLE, nullable, 0, NULL);
		rc = put_short(&desc->head, desc->dbc->width, desc->rec[number - 1].name, name, name ? size : 0, length);
	}
	return leave_desc(desc, rc);
}

ENTRY SQLSetDescRec(SQLHDESC handle, SQLSMALLINT number, SQLSMALLINT type, SQLSMALLINT subtype, SQLLEN length,
	SQLSMALLINT precision, SQLSMALLINT scale, SQLPOINTER data, SQLLEN *octet_length, SQLLEN *indicator)
{
	SQLRETURN rc;
	ENTER_DESC(handle);

	rc = desc_set_field(desc, number, SQL_DESC_TYPE, (SQLPOINTER)(intptr_t)type, 0);
	if (SQL_SUCCEEDED(rc)) {
		desc_set_field(desc, number, SQL_DESC_DATETIME_INTERVAL_CODE, (SQLPOINTER)(intptr_t)subtype, 0);
		desc_set_field(desc, number, SQL_DESC_OCTET_LENGTH, (SQLPOINTER)(intptr_t)length, 0);
		desc_set_field(desc, number, SQL_DESC_PRECISION, (SQLPOINTER)(intptr_t)precision, 0);
		desc_set_field(desc, number, SQL_DESC_SCALE, (SQLPOINTER)(intptr_t)scale, 0);
		desc_set_field(desc, number, SQL_DESC_OCTET_LENGTH_PTR, octet_length, 0);
		desc_set_field(desc, number, SQL_DESC_INDICATOR_PTR, indicator, 0);
		rc = desc_set_field(desc, number, SQL_DESC_DATA_PTR, data, 0);
	}
	return leave_desc(desc, rc);
}

ENTRY SQLCopyDesc(SQLHDESC from, SQLHDESC to)
{
	Desc *source = handle_check(from, SQL_HANDLE_DESC);
	SQLRETURN rc;
	ENTER_DESC(to);

	if (!source) {
		mutex_unlock(&desc->dbc->lock);
		return SQL_INVALID_HANDLE;
	}
	if (source->dbc != desc->dbc) {
		mutex_lock(&source->dbc->lock);
	}
	rc = desc_copy(source, desc);
	if (source->dbc != desc->dbc) {
		mutex_unlock(&source->dbc->lock);
	}
	return leave_desc(desc, rc);
}
