/*
 * fourd-odbc - connection strings, data sources, connection attributes.
 *
 * Copyright (c) 2026 Keisuke Miyako
 * SPDX-License-Identifier: MIT
 */
#include "driver.h"
#include "profile.h"

enum { K_TEXT, K_NUMBER, K_BOOL };
static const struct {
	const char *name;
	int kind;
	size_t offset;
	unsigned int minimum, maximum;
} keys[] = {
	{"DSN", K_TEXT, offsetof(Settings, dsn), 0, 0},
	{"Driver", K_TEXT, offsetof(Settings, driver), 0, 0},
	{"Server", K_TEXT, offsetof(Settings, server), 0, 0},
	{"Port", K_NUMBER, offsetof(Settings, port), 1, 65535},
	{"UID", K_TEXT, offsetof(Settings, user), 0, 0},
	{"PWD", K_TEXT, offsetof(Settings, password), 0, 0},
	{"ConnectTimeout", K_NUMBER, offsetof(Settings, connect_timeout), 1, INT32_MAX / 1000},
	{"ReadTimeout", K_NUMBER, offsetof(Settings, read_timeout), 0, INT32_MAX / 1000},
	{"PageSize", K_NUMBER, offsetof(Settings, page_size), 1, INT32_MAX},
	{"ImageTypes", K_TEXT, offsetof(Settings, image_types), 0, 0},
	{"SSLMode", K_TEXT, offsetof(Settings, ssl_mode), 0, 0},
	{"SSLCA", K_TEXT, offsetof(Settings, ssl_ca), 0, 0},
	{"SSLCert", K_TEXT, offsetof(Settings, ssl_cert), 0, 0},
	{"SSLKey", K_TEXT, offsetof(Settings, ssl_key), 0, 0},
	{"SSLHostname", K_TEXT, offsetof(Settings, ssl_hostname), 0, 0},
	{"MaxVarchar", K_NUMBER, offsetof(Settings, max_varchar), 1, 32767},
	{"ObjectsAsJSON", K_BOOL, offsetof(Settings, objects_as_json), 0, 0},
	{"TranslateQuotes", K_BOOL, offsetof(Settings, translate_quotes), 0, 0},
	{"StatementRollback", K_BOOL, offsetof(Settings, statement_rollback), 0, 0},
};
#define KEY_COUNT ((int)(sizeof(keys) / sizeof(keys[0])))

/* A server has one database; the others are for the driver manager or are sent
 * by programs that were made for SQL Server. */
static const char *const ignored[] = {
	"Database", "Description", "FILEDSN", "SAVEFILE", "Trace", "TraceFile", "APP", "WSID", "LANGUAGE",
	"DriverUnicodeType", "DriverManagerEncoding", "Setup",
};

static void wipe(char *text)
{
	volatile char *p = text;

	while (p && *p) {
		*p++ = '\0';
	}
	free(text);
}

void settings_free(Settings *settings)
{
	int i;

	for (i = 0; i < KEY_COUNT; i++) {
		if (keys[i].kind == K_TEXT) {
			wipe(*(char **)((char *)settings + keys[i].offset));
		}
	}
	memset(settings, 0, sizeof(*settings));
}

static void settings_init(Settings *settings)
{
	settings_free(settings);
	settings->server = xstrdup("localhost");
	settings->port = FOURD_DEFAULT_PORT;
	settings->connect_timeout = 30;
	settings->page_size = FOURD_DEFAULT_FETCH_PAGE_SIZE;
	settings->ssl_mode = xstrdup("disabled");
	settings->max_varchar = 4000;
	settings->translate_quotes = settings->statement_rollback = true;
}

static int find_key(const char *name)
{
	int i;

	for (i = 0; i < KEY_COUNT; i++) {
		if (ascii_casecmp(keys[i].name, name) == 0) {
			return i;
		}
	}
	return -1;
}

static SQLRETURN set_key(Dbc *dbc, int key, const char *value)
{
	void *field = (char *)&dbc->settings + keys[key].offset;

	if (keys[key].kind == K_TEXT) {
		if (field == &dbc->settings.image_types
				&& value[strspn(value, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789 .-+/")]) {
			return diag_add(&dbc->head, "HY024", 0,
				"Invalid ImageTypes: expected names separated by spaces, such as \"png jpg\"");
		}
		wipe(*(char **)field);
		*(char **)field = xstrdup(value);
	} else if (keys[key].kind == K_BOOL) {
		*(bool *)field = !(*value == '\0' || strcmp(value, "0") == 0 || ascii_casecmp(value, "no") == 0
			|| ascii_casecmp(value, "false") == 0 || ascii_casecmp(value, "off") == 0);
	} else {
		char *end;
		long long number = strtoll(value, &end, 10);

		if (!*value || *end || number < (long long)keys[key].minimum || number > (long long)keys[key].maximum) {
			return diag_add(&dbc->head, "HY024", 0, "Invalid %s: expected a number from %u to %u",
				keys[key].name, keys[key].minimum, keys[key].maximum);
		}
		*(unsigned int *)field = (unsigned int)number;
	}
	return SQL_SUCCESS;
}

static SQLRETURN read_dsn(Dbc *dbc, const char *dsn, const bool *given)
{
	int i;

	for (i = 0; i < KEY_COUNT; i++) {
		char *value;
		SQLRETURN rc = SQL_SUCCESS;

		if (given[i] || i < 2) {
			continue;
		}
		value = profile_read(dsn, keys[i].name);
		if (value && *value) {
			rc = set_key(dbc, i, value);
		}
		wipe(value);
		if (!SQL_SUCCEEDED(rc)) {
			return rc;
		}
	}
	return SQL_SUCCESS;
}

static SQLRETURN open_connection(Dbc *dbc, SQLRETURN so_far)
{
	SQLRETURN rc = wire_connect(dbc);

	return rc == SQL_SUCCESS ? so_far : rc;
}

SQLRETURN connect_dsn(Dbc *dbc, const char *dsn, const char *user, const char *password)
{
	bool given[KEY_COUNT] = {false};
	SQLRETURN rc;

	settings_init(&dbc->settings);
	dbc->settings.dsn = xstrdup(dsn && *dsn ? dsn : "Default");
	rc = read_dsn(dbc, dbc->settings.dsn, given);
	if (!SQL_SUCCEEDED(rc)) {
		return rc;
	}
	if (user && *user) {
		set_key(dbc, find_key("UID"), user);
	}
	if (password && *password) {
		set_key(dbc, find_key("PWD"), password);
	}
	return open_connection(dbc, SQL_SUCCESS);
}

static bool is_space(char c)
{
	return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

/* Reads "key=value" or "key={value}" and moves on. Returns false at the end. */
static bool next_pair(const char **at, char **key, char **value)
{
	const char *p = *at, *start;
	Str text = {0};

	while (is_space(*p) || *p == ';') {
		p++;
	}
	if (!*p) {
		return false;
	}
	start = p;
	while (*p && *p != '=' && *p != ';') {
		p++;
	}
	*key = xstrndup(start, (size_t)(p - start));
	while (**key && is_space((*key)[strlen(*key) - 1])) {
		(*key)[strlen(*key) - 1] = '\0';
	}
	str_add(&text, "", 0);
	if (*p == '=') {
		p++;
		while (is_space(*p)) {
			p++;
		}
		if (*p == '{') {
			for (p++; *p && (*p != '}' || p[1] == '}'); p++) {
				str_add(&text, p, 1);
				if (*p == '}') {
					p++;
				}
			}
			while (*p && *p != ';') {
				p++;
			}
		} else {
			start = p;
			while (*p && *p != ';') {
				p++;
			}
			str_add(&text, start, (size_t)(p - start));
			while (text.length && is_space(text.data[text.length - 1])) {
				text.data[--text.length] = '\0';
			}
		}
	}
	*value = text.data;
	*at = p;
	return true;
}

static void add_pair(Str *out, const char *key, const char *value)
{
	const char *p;

	str_puts(out, key);
	str_puts(out, "=");
	if (value[strcspn(value, "[]{}(),;?*=!@")] || *value == ' ' || ascii_casecmp(key, "Driver") == 0) {
		str_puts(out, "{");
		for (p = value; *p; p++) {
			str_add(out, p, 1);
			if (*p == '}') {
				str_puts(out, "}");
			}
		}
		str_puts(out, "}");
	} else {
		str_puts(out, value);
	}
	str_puts(out, ";");
}

SQLRETURN connect_string(Dbc *dbc, const char *text, SQLUSMALLINT completion, Str *completed)
{
	bool given[KEY_COUNT] = {false};
	SQLRETURN rc = SQL_SUCCESS, result = SQL_SUCCESS;
	const char *at = text;
	char *key, *value;
	size_t i;

	settings_init(&dbc->settings);
	str_add(completed, "", 0);
	while (SQL_SUCCEEDED(rc) && next_pair(&at, &key, &value)) {
		int k = find_key(key);

		if (k >= 0 && !given[k]) { /* the first one counts */
			/* DSN and DRIVER exclude each other: the first one wins again. */
			if (!(k < 2 && given[1 - k])) {
				rc = set_key(dbc, k, value);
				add_pair(completed, keys[k].name, value);
			}
			given[k] = true;
		} else if (k < 0) {
			for (i = 0; i < sizeof(ignored) / sizeof(ignored[0]) && ascii_casecmp(ignored[i], key) != 0; i++) {
			}
			if (i == sizeof(ignored) / sizeof(ignored[0])) {
				result = diag_add(&dbc->head, "01S00", 0, "Unknown connection string keyword \"%.64s\"", key);
			}
		}
		free(key);
		wipe(value);
	}
	if (SQL_SUCCEEDED(rc) && dbc->settings.dsn && *dbc->settings.dsn) {
		rc = read_dsn(dbc, dbc->settings.dsn, given);
	}
	if (!SQL_SUCCEEDED(rc)) {
		return rc;
	}
	if (completion != SQL_DRIVER_NOPROMPT && !(dbc->settings.user && *dbc->settings.user)) {
		return diag_add(&dbc->head, "IM008", 0,
			"The connection string has no UID, and this driver has no window to ask for it");
	}
	return open_connection(dbc, result);
}

SQLRETURN disconnect(Dbc *dbc)
{
	if (!dbc->server) {
		return diag_add(&dbc->head, "08003", 0, "Not connected");
	}
	if (dbc->depth && !dbc->transaction_failed && !dbc->autocommit) {
		return diag_add(&dbc->head, "25000", 0, "A transaction is still open; end it with SQLEndTran");
	}
	while (dbc->statements) {
		free_stmt(dbc->statements);
	}
	while (dbc->descriptors) {
		free_desc(dbc->descriptors);
	}
	wire_close(dbc);
	columns_free(dbc->columns);
	dbc->columns = NULL;
	dbc->has_changes = dbc->transaction_failed = false;
	dbc->depth = dbc->unsettled = 0;
	return SQL_SUCCESS;
}

/* Ends all that is open, and what may be. 4D takes a COMMIT or ROLLBACK too many
 * without complaint, and it has no effect. */
bool settle_transactions(Dbc *dbc, Head *head, bool commit)
{
	while (dbc->depth || dbc->unsettled) {
		if (!wire_control(dbc, head, commit ? "COMMIT TRANSACTION" : "ROLLBACK TRANSACTION")) {
			return false;
		}
		if (dbc->unsettled) {
			dbc->unsettled--;
		} else {
			dbc->depth--;
		}
	}
	dbc->has_changes = false;
	return true;
}

/* After an error that nothing kept from 4D's transaction: it may be over, so it
 * is ended now. If that costs the application something, nothing is accepted
 * until it has ended it as well; otherwise it is started anew. */
void abandon_transaction(Dbc *dbc, Head *head)
{
	bool changes = dbc->has_changes;
	unsigned int depth = dbc->depth;
	int code = wire_last_error(dbc);

	if (!settle_transactions(dbc, head, false)) {
		wire_drop(dbc); /* rather than go on in the dark */
	} else if (changes) {
		dbc->transaction_failed = true;
		dbc->depth = depth;
	} else if (dbc->autocommit || depth > 1) { /* else the next statement starts one */
		for (; dbc->depth < depth; dbc->depth++) {
			if (!wire_control(dbc, head, "START TRANSACTION")) {
				wire_drop(dbc);
				break;
			}
		}
	}
	dbc->server->error_code = code; /* the one that counts */
}

SQLRETURN end_transaction(Dbc *dbc, SQLSMALLINT completion)
{
	if (completion != SQL_COMMIT && completion != SQL_ROLLBACK) {
		return diag_add(&dbc->head, "HY012", 0, "Invalid transaction operation");
	}
	if (!dbc->server) {
		return diag_add(&dbc->head, "08003", 0, "Not connected");
	}
	if (dbc->transaction_failed) {
		dbc->transaction_failed = false;
		dbc->depth = 0;
		return completion == SQL_ROLLBACK ? SQL_SUCCESS : diag_add(&dbc->head, "25S03", 0,
			"A statement failed, and the whole transaction was rolled back");
	}
	if (!dbc->depth) {
		/* Nothing was done since the last one, or it went with the connection. */
		if (!dbc->autocommit && !wire_is_connected(dbc)) {
			return diag_add(&dbc->head, "08S01", -1, "The connection to the 4D SQL server was lost");
		}
		return SQL_SUCCESS;
	}
	return settle_transactions(dbc, &dbc->head, completion == SQL_COMMIT) ? SQL_SUCCESS : SQL_ERROR;
}

/* ------------------------------------------------------------------------ */

SQLRETURN dbc_get_attribute(Dbc *dbc, SQLINTEGER attribute, SQLPOINTER value, SQLINTEGER size, SQLINTEGER *length)
{
	SQLUINTEGER number = 0;

	switch (attribute) {
		case SQL_ATTR_ACCESS_MODE: number = SQL_MODE_READ_WRITE; break;
		case SQL_ATTR_AUTOCOMMIT: number = dbc->autocommit ? SQL_AUTOCOMMIT_ON : SQL_AUTOCOMMIT_OFF; break;
		case SQL_ATTR_LOGIN_TIMEOUT: number = dbc->has_login_timeout ? dbc->login_timeout : 30; break;
		case SQL_ATTR_CONNECTION_TIMEOUT:
			number = dbc->has_connection_timeout ? dbc->connection_timeout : dbc->settings.read_timeout;
			break;
		case SQL_ATTR_CONNECTION_DEAD: number = wire_is_alive(dbc) ? SQL_CD_FALSE : SQL_CD_TRUE; break;
		case SQL_ATTR_TXN_ISOLATION: number = SQL_TXN_READ_COMMITTED; break;
		case SQL_ATTR_METADATA_ID: number = dbc->metadata_id; break;
		case SQL_ATTR_AUTO_IPD: number = SQL_FALSE; break;
		case SQL_ATTR_ASYNC_ENABLE: number = SQL_ASYNC_ENABLE_OFF; break;
		case SQL_ATTR_PACKET_SIZE: number = 0; break;
		case SQL_ATTR_APP_WCHAR_TYPE: number = dbc->width == 2 ? IODBC_UTF16 : IODBC_UCS4; break;
		case SQL_ATTR_CURRENT_CATALOG: {
			SQLLEN n = 0;
			SQLRETURN rc = put_text(&dbc->head, dbc->width, "", value, size, &n, true);

			if (length) {
				*length = (SQLINTEGER)n;
			}
			return rc;
		}
		default:
			return diag_add(&dbc->head, "HYC00", 0, "Connection attribute %d is not supported", (int)attribute);
	}
	if (value) {
		memcpy(value, &number, sizeof(number));
	}
	if (length) {
		*length = sizeof(number);
	}
	return SQL_SUCCESS;
}

SQLRETURN dbc_set_attribute(Dbc *dbc, SQLINTEGER attribute, SQLPOINTER value, SQLINTEGER length)
{
	SQLUINTEGER number = (SQLUINTEGER)(uintptr_t)value;

	(void)length;
	switch (attribute) {
		case SQL_ATTR_APP_WCHAR_TYPE: /* iODBC says what it is going to send */
#ifndef _WIN32
			if (number == IODBC_UTF16 || number == IODBC_UCS4) {
				dbc->width = number == IODBC_UTF16 ? 2 : 4;
				dbc->width_is_known = true;
				dbc->env->width = dbc->width;
				return SQL_SUCCESS;
			}
#endif
			return diag_add(&dbc->head, "HYC00", 0, "Unsupported character type");
		case SQL_ATTR_AUTOCOMMIT:
			if (number != SQL_AUTOCOMMIT_ON && number != SQL_AUTOCOMMIT_OFF) {
				return diag_add(&dbc->head, "HY024", 0, "Invalid value for SQL_ATTR_AUTOCOMMIT");
			}
			if (number == SQL_AUTOCOMMIT_ON && !dbc->autocommit && dbc->depth) {
				SQLRETURN rc = end_transaction(dbc, SQL_COMMIT);

				if (!SQL_SUCCEEDED(rc)) {
					return rc;
				}
			}
			dbc->autocommit = number == SQL_AUTOCOMMIT_ON;
			return SQL_SUCCESS;
		case SQL_ATTR_LOGIN_TIMEOUT:
			dbc->login_timeout = number;
			dbc->has_login_timeout = true;
			return SQL_SUCCESS;
		case SQL_ATTR_CONNECTION_TIMEOUT:
			dbc->connection_timeout = number > INT32_MAX / 1000 ? INT32_MAX / 1000 : number;
			dbc->has_connection_timeout = true;
			wire_set_read_timeout(dbc);
			return SQL_SUCCESS;
		case SQL_ATTR_METADATA_ID:
			dbc->metadata_id = number != 0;
			return SQL_SUCCESS;
		case SQL_ATTR_TXN_ISOLATION:
			if (number == SQL_TXN_READ_COMMITTED) {
				return SQL_SUCCESS;
			}
			return diag_add(&dbc->head, "HYC00", 0, "4D has no choice of isolation levels");
		case SQL_ATTR_ACCESS_MODE: /* a hint: the server would not know */
			return number == SQL_MODE_READ_WRITE ? SQL_SUCCESS
				: diag_add(&dbc->head, "01S02", 0, "4D has no read-only connections; the connection can write");
		case SQL_ATTR_PACKET_SIZE:
			return diag_add(&dbc->head, "01S02", 0, "The packet size cannot be chosen");
		case SQL_ATTR_ASYNC_ENABLE:
			if (number == SQL_ASYNC_ENABLE_OFF) {
				return SQL_SUCCESS;
			}
			return diag_add(&dbc->head, "HYC00", 0, "Asynchronous calls are not supported");
		case SQL_ATTR_QUIET_MODE: /* there are no windows */
		case SQL_ATTR_ODBC_CURSORS:
		case SQL_ATTR_TRACE:
		case SQL_ATTR_TRACEFILE:
			return SQL_SUCCESS;
		case SQL_ATTR_CURRENT_CATALOG:
			return diag_add(&dbc->head, "HYC00", 0, "A 4D server has one database");
		default:
			return diag_add(&dbc->head, "HYC00", 0, "Connection attribute %d is not supported", (int)attribute);
	}
}
