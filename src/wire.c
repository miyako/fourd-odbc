/*
 * fourd-odbc - the connection to the server.
 *
 * The only file that uses more of lib4d_sql than its public header. The library
 * is always compiled in from the pinned submodule, and three things need it:
 * naming the picture formats at login, closing a connection whose replies can
 * no longer be told apart, and setting a time limit on the socket.
 *
 * Copyright (c) 2026 Keisuke Miyako
 * SPDX-License-Identifier: MIT
 */
#include "driver.h"
#include "fourd_int.h"

#ifndef _WIN32
# include <errno.h>
# include <signal.h>
# include <sys/time.h>
# include <time.h>
#endif

#define LOST "The connection to the 4D SQL server was lost"

/* Writing to a connection that the server closed raises SIGPIPE, which would
 * end the host process. macOS can switch that off for a socket; on Linux it is
 * held back during the call and removed if it came. */
#if defined(_WIN32) || defined(__APPLE__)
typedef int PipeGuard;
static void guard_begin(PipeGuard *guard) { (void)guard; }
static void guard_end(PipeGuard *guard) { (void)guard; }
#else
typedef struct {
	sigset_t before;
	bool was_pending;
} PipeGuard;

static void guard_begin(PipeGuard *guard)
{
	sigset_t set;

	sigpending(&set);
	guard->was_pending = sigismember(&set, SIGPIPE) == 1;
	sigemptyset(&set);
	sigaddset(&set, SIGPIPE);
	pthread_sigmask(SIG_BLOCK, &set, &guard->before);
}

static void guard_end(PipeGuard *guard)
{
	if (!guard->was_pending) {
		struct timespec none = {0, 0};
		sigset_t set;

		sigemptyset(&set);
		sigaddset(&set, SIGPIPE);
		while (sigtimedwait(&set, NULL, &none) == -1 && errno == EINTR) {
		}
	}
	pthread_sigmask(SIG_SETMASK, &guard->before, NULL);
}
#endif

/* The library's own SQLSTATEs are partly PostgreSQL's. */
static const struct {
	int code;
	const char *state;
	const char *detail;
} known_errors[] = {
	{1101, "42S02", "table does not exist"},
	{1102, "42S22", "column does not exist"},
	{1103, "42S02", "table is not in the FROM clause"},
	{1104, "42000", "ambiguous column name"},
	{1105, "42000", "alias is the same as a table name"},
	{1108, "HY004", "incompatible types; 4D does not convert between text and numbers"},
	{1110, "07002", "wrong number of parameters"},
	{1111, "HY105", "incompatible parameter type"},
	{1112, "42000", "unknown function"},
	{1113, "22012", "division by zero"},
	{1124, "HY004", "values of different types in one predicate"},
	{1125, "22019", "ESCAPE is not one character"},
	{1126, "22019", "bad ESCAPE character"},
	{1127, "22025", "unknown escape sequence in LIKE"},
	{1132, "21S01", "number of values does not match number of columns"},
	{1133, "42S21", "column named twice in INSERT"},
	{1134, "23000", "column does not allow NULL"},
	{1135, "42S21", "column named twice in UPDATE"},
	{1136, "42S01", "table already exists"},
	{1137, "42S21", "column named twice in CREATE TABLE"},
	{1138, "42S21", "column named twice in a list"},
	{1153, "HY090", "bad length of a data type"},
	{1203, "HYC00", "not implemented by 4D"},
	{1214, "22003", "value out of range"},
	{1206, "HY000", "failed to delete a record; it may be locked"},
	{1220, "HY000", "failed to load a record"},
	{1221, "HY000", "the record is locked by another transaction"},
	{1248, "23000", "duplicate value in a unique column"},
	{1301, "42000", "syntax error, or a reserved word that needs [brackets]"},
	{1605, "42000", "unexpected character"},
};

static const char *state_of(int code, const char **detail)
{
	size_t i;

	*detail = NULL;
	if (code == -1) {
		return "08S01";
	}
	for (i = 0; i < sizeof(known_errors) / sizeof(known_errors[0]); i++) {
		if (known_errors[i].code == code) {
			*detail = known_errors[i].detail;
			return known_errors[i].state;
		}
	}
	if (code >= 1501 && code <= 1551) {
		*detail = "not a date or time that 4D understands";
		return "22007";
	}
	return code >= 1600 && code < 1700 ? "42000" : "HY000";
}

/* After these the bytes that follow are not a reply header any more. */
static bool replies_are_lost(const FOURD *server)
{
	FOURD_LONG8 code = server->error_code;

	/* 3000 to 3014: the server refused the request without reading its
	 * parameters. 3005, an unknown statement, is harmless. */
	return code == -1 || (code >= 3000 && code <= 3014 && code != 3005)
		|| strncmp(server->error_string, "server reported an error for", 28) == 0;
}

static void drop(FOURD *server)
{
	if (server->connected) {
		fourd_socket_disconnect(server);
	}
}

static void transactions_are_gone(Dbc *dbc)
{
	dbc->has_changes = false;
	dbc->depth = dbc->unsettled = 0;
}

void wire_drop(Dbc *dbc)
{
	if (dbc->server) {
		drop(dbc->server);
	}
	transactions_are_gone(dbc);
}

static void report(Dbc *dbc, Head *head)
{
	FOURD *server = dbc->server;
	int code = fourd_errno(server);
	const char *detail;
	const char *state = state_of(code, &detail);

	if (code == -1) {
		diag_add(head, state, -1, "%s: %s", LOST, server->error_string);
	} else if (detail) {
		diag_add(head, state, code, "[4D] %s (%s)", server->error_string, detail);
	} else {
		diag_add(head, state, code, "[4D] %s", server->error_string);
	}
	if (replies_are_lost(server)) {
		drop(server);
		transactions_are_gone(dbc);
	}
}

static bool check_connected(Dbc *dbc, Head *head)
{
	if (wire_is_connected(dbc)) {
		return true;
	}
	diag_add(head, dbc->server ? "08S01" : "08003", -1, dbc->server ? LOST : "Not connected");
	return false;
}

int wire_last_error(Dbc *dbc)
{
	return dbc->server ? fourd_errno(dbc->server) : -1;
}

bool wire_is_connected(Dbc *dbc)
{
	return dbc->server && dbc->server->connected;
}

bool wire_is_alive(Dbc *dbc)
{
	char byte;

	if (!wire_is_connected(dbc)) {
		return false;
	}
#ifdef _WIN32
	{
		fd_set set;
		struct timeval none = {0, 0};

		FD_ZERO(&set);
		FD_SET(dbc->server->socket, &set);
		return select(0, &set, NULL, NULL, &none) != 1 || recv(dbc->server->socket, &byte, 1, MSG_PEEK) > 0;
	}
#else
	{
		ssize_t n = recv(dbc->server->socket, &byte, 1, MSG_PEEK | MSG_DONTWAIT);

		return n > 0 || (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR));
	}
#endif
}

static void set_timeout(FOURD *server, unsigned int seconds)
{
#ifdef _WIN32
	DWORD timeout = seconds * 1000u;
#else
	struct timeval timeout = {0, 0};
	timeout.tv_sec = (time_t)seconds;
#endif
	setsockopt(server->socket, SOL_SOCKET, SO_RCVTIMEO, (const char *)&timeout, sizeof(timeout));
	setsockopt(server->socket, SOL_SOCKET, SO_SNDTIMEO, (const char *)&timeout, sizeof(timeout));
}

void wire_set_read_timeout(Dbc *dbc)
{
	if (wire_is_connected(dbc)) {
		set_timeout(dbc->server, dbc->has_connection_timeout ? dbc->connection_timeout : dbc->settings.read_timeout);
	}
}

static int open_socket(FOURD *server, const Settings *settings, unsigned int seconds)
{
	int status = fourd_socket_connect(server, settings->server, settings->port, seconds * 1000);

	if (status == FOURD_OK) {
#ifdef __APPLE__
		int on = 1;
		setsockopt(server->socket, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on));
#endif
		set_timeout(server, seconds);
	}
	return status;
}

static bool tls_mode(const char *text, FOURD_TLS_MODE *mode)
{
	static const char *const names[] = {"disabled", "preferred", "required", "verify_ca", "verify_full"};
	int i;

	for (i = 0; i < 5; i++) {
		if (ascii_casecmp(text, names[i]) == 0) {
			*mode = (FOURD_TLS_MODE)i;
			return true;
		}
	}
	return false;
}

static const char *none_if_empty(const char *text)
{
	return text && *text ? text : NULL;
}

#ifndef _WIN32
/* OpenSSL is linked in, so it does not know where this system keeps its
 * certificates. NULL leaves the choice to OpenSSL and its environment. */
static const char *system_authorities(void)
{
	static const char *const files[] = {
		"/etc/ssl/certs/ca-certificates.crt", /* Debian, Alpine, Arch */
		"/etc/pki/tls/certs/ca-bundle.crt", /* Red Hat */
		"/etc/ssl/ca-bundle.pem", /* SUSE */
		"/etc/ssl/cert.pem", /* macOS */
	};
	size_t i;

	if (getenv("SSL_CERT_FILE") || getenv("SSL_CERT_DIR")) {
		return NULL;
	}
	for (i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
		if (access(files[i], R_OK) == 0) {
			return files[i];
		}
	}
	return NULL;
}
#endif

/* fourd_connect_ex() does not let us name the picture formats. */
SQLRETURN wire_connect(Dbc *dbc)
{
	const Settings *settings = &dbc->settings;
	unsigned int seconds = dbc->has_login_timeout && dbc->login_timeout ? dbc->login_timeout : settings->connect_timeout;
	FOURD_INTERNAL *internal;
	FOURD_OPTIONS *options;
	FOURD *server;
	PipeGuard guard;
	FOURD_TLS_MODE mode;
	int status;

	if (!tls_mode(settings->ssl_mode, &mode)) {
		return diag_add(&dbc->head, "HY024", 0,
			"Invalid SSLMode: expected disabled, preferred, required, verify_ca or verify_full");
	}
	if (seconds > INT32_MAX / 1000) {
		seconds = INT32_MAX / 1000;
	}
	server = fourd_init();
	if (!server) {
		return diag_add(&dbc->head, "HY001", 0, "Cannot initialize the 4D SQL client library");
	}
	internal = fourd_internal(server);
	options = &internal->options;
	fourd_options_init(options);
	options->connect_timeout_ms = seconds * 1000;
	options->fetch_page_size = settings->page_size;
	options->tls_mode = mode;
	options->tls_ca_file = none_if_empty(settings->ssl_ca);
	if (!options->tls_ca_file && (mode == FOURD_TLS_VERIFY_CA || mode == FOURD_TLS_VERIFY_FULL)) {
#ifdef _WIN32
		diag_add(&dbc->head, "HY024", 0, "SSLMode=%s needs SSLCA on Windows: a PEM file with the authorities to trust",
			settings->ssl_mode);
		fourd_free(server);
		return SQL_ERROR;
#else
		options->tls_ca_file = system_authorities();
#endif
	}
	options->tls_cert_file = none_if_empty(settings->ssl_cert);
	options->tls_key_file = none_if_empty(settings->ssl_key);
	options->tls_hostname = none_if_empty(settings->ssl_hostname);
	internal->port = settings->port;
	internal->host = strdup(settings->server);
	internal->tls_hostname = options->tls_hostname ? strdup(options->tls_hostname) : NULL;
	snprintf(internal->protocol_version, sizeof(internal->protocol_version), "13.0");
	options->protocol_version = internal->protocol_version;

	guard_begin(&guard);
	status = open_socket(server, settings, seconds);
	if (status == FOURD_OK && mode != FOURD_TLS_DISABLED) {
		status = fourd_tls_start(server, mode);
		if (status != FOURD_OK && mode == FOURD_TLS_PREFERRED) {
			fourd_socket_disconnect(server);
			status = open_socket(server, settings, seconds);
			server->tls_active = 0;
		}
		if (status == FOURD_OK) {
			set_timeout(server, seconds); /* the handshake reset it */
		}
	}
	if (status == FOURD_OK) {
		status = fourd_protocol_login(server, settings->user ? settings->user : "",
			settings->password ? settings->password : "", settings->image_types ? settings->image_types : "");
	}
	/* These belong to the settings. */
	options->tls_ca_file = options->tls_cert_file = options->tls_key_file = options->tls_hostname = NULL;
	if (status != FOURD_OK) {
		int code = fourd_errno(server);

		/* The server answers a bad login with its "ambiguous alias" number. */
		if (code == 1105) {
			diag_add(&dbc->head, "28000", code, "[4D] Wrong user name or password");
		} else {
			diag_add(&dbc->head, "08001", code, "Cannot connect to the 4D SQL server: %s", server->error_string);
		}
		drop(server);
		fourd_free(server);
		guard_end(&guard);
		return SQL_ERROR;
	}
	guard_end(&guard);
	dbc->server = server;
	wire_set_read_timeout(dbc);
	return SQL_SUCCESS;
}

void wire_close(Dbc *dbc)
{
	PipeGuard guard;

	if (dbc->server) {
		guard_begin(&guard);
		if (dbc->server->connected && !wire_is_alive(dbc)) {
			drop(dbc->server);
		}
		if (dbc->server->connected && !dbc->has_connection_timeout && !dbc->settings.read_timeout) {
			set_timeout(dbc->server, 10); /* for the answer to LOGOUT */
		}
		fourd_free(dbc->server);
		guard_end(&guard);
		dbc->server = NULL;
	}
}

static bool bind_value(FOURD_STATEMENT *request, unsigned int index, const Param *p)
{
	switch (p->kind) {
		case P_BOOL: {
			FOURD_BOOLEAN value = p->i != 0;
			return fourd_bind_param(request, index, VK_BOOLEAN, &value) == FOURD_OK;
		}
		case P_INT:
			if (p->i >= INT32_MIN && p->i <= INT32_MAX) {
				FOURD_LONG value = (FOURD_LONG)p->i;
				return fourd_bind_param(request, index, VK_LONG, &value) == FOURD_OK;
			} else {
				FOURD_LONG8 value = p->i;
				return fourd_bind_param(request, index, VK_LONG8, &value) == FOURD_OK;
			}
		case P_REAL: {
			FOURD_REAL value = p->r;
			return fourd_bind_param(request, index, VK_REAL, &value) == FOURD_OK;
		}
		case P_TIME: {
			FOURD_DURATION value = p->i;
			return fourd_bind_param(request, index, VK_DURATION, &value) == FOURD_OK;
		}
		case P_TEXT: {
			FOURD_STRING value;

			if (p->length > INT32_MAX / 2) {
				return false;
			}
			value.length = (int32_t)p->length;
			value.data = p->data;
			return fourd_bind_param(request, index, VK_STRING, &value) == FOURD_OK;
		}
		case P_BLOB: {
			FOURD_BLOB value;

			if (p->length > INT32_MAX) {
				return false;
			}
			value.length = (int32_t)p->length;
			value.data = p->data;
			return fourd_bind_param(request, index, VK_BLOB, &value) == FOURD_OK;
		}
		default:
			return false;
	}
}

FOURD_RESULT *wire_execute(Dbc *dbc, Head *head, const char *sql, const Param *params, int count)
{
	FOURD_STATEMENT *request;
	FOURD_RESULT *result;
	unsigned int bound = 0;
	PipeGuard guard;
	bool ok = true;
	int i;

	dbc->was_sent = false;
	if (!check_connected(dbc, head)) {
		return NULL;
	}
	request = fourd_prepare_statement(dbc->server, sql);
	for (i = 0; request && ok && i < count; i++) {
		if (params[i].kind != P_NULL) { /* written into the text: 4D refuses NULL parameters */
			ok = bind_value(request, bound++, &params[i]);
		}
	}
	if (!request || !ok) {
		fourd_free_statement(request);
		diag_add(head, "HY001", 0, "A parameter value is too large, or there is not enough memory");
		return NULL;
	}
	guard_begin(&guard);
	dbc->was_sent = true;
	result = fourd_exec_statement(request);
	fourd_free_statement(request);
	if (!result) {
		report(dbc, head);
	}
	guard_end(&guard);
	return result;
}

static void close_on_server(Dbc *dbc, FOURD_RESULT *result)
{
	if (result->id_statement && wire_is_connected(dbc)
			&& fourd_close_statement(result) != FOURD_OK && replies_are_lost(dbc->server)) {
		drop(dbc->server);
		transactions_are_gone(dbc);
	}
	result->id_statement = 0;
}

static bool all_rows_are_here(const FOURD_RESULT *result)
{
	return result->first_row + result->row_count_sent >= result->row_count;
}

/* 1: on a row, 0: no more, -1: failed */
int wire_next_row(Dbc *dbc, Head *head, FOURD_RESULT *result)
{
	PipeGuard guard;
	int status;

	guard_begin(&guard);
	if (!all_rows_are_here(result) && result->numRow + 1 >= (int)(result->first_row + result->row_count_sent)
			&& !check_connected(dbc, head)) {
		status = -1;
	} else {
		status = fourd_next_row(result);
		if (status < 0) {
			report(dbc, head);
		} else if (all_rows_are_here(result)) {
			close_on_server(dbc, result);
		}
	}
	guard_end(&guard);
	return status;
}

void wire_free_result(Dbc *dbc, FOURD_RESULT *result)
{
	PipeGuard guard;

	if (result) {
		guard_begin(&guard);
		close_on_server(dbc, result);
		fourd_free_result(result);
		guard_end(&guard);
	}
}

/* For a statement without rows that the driver sends for itself. */
bool wire_control(Dbc *dbc, Head *head, const char *sql)
{
	FOURD_RESULT *result = wire_execute(dbc, head, sql, NULL, 0);

	wire_free_result(dbc, result);
	return result != NULL;
}
