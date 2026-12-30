/*
 * fourd-odbc - internal declarations.
 *
 * Text is UTF-8 inside the driver and UTF-16LE in values that come from or go
 * to 4D. What a "wide" character is depends on the driver manager: two bytes
 * on Windows and with unixODBC, usually four with iODBC. The width is therefore
 * a property of the connection, and wide buffers are passed around as void *.
 *
 * Copyright (c) 2026 Keisuke Miyako
 * SPDX-License-Identifier: MIT
 */
#ifndef FOURD_ODBC_DRIVER_H
#define FOURD_ODBC_DRIVER_H

#include "fourd.h" /* before windows.h, for winsock2.h */

#ifdef _WIN32
# include <windows.h>
#else
# include <pthread.h>
#endif

#include <sql.h>
#include <sqlext.h>
#include <sqlucode.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "version.h"

#define DRIVER_NAME "4D (fourd-odbc)"
#ifdef _WIN32
# define DRIVER_FILE "fourdodbc.dll"
#elif defined(__APPLE__)
# define DRIVER_FILE "libfourdodbc.dylib"
#else
# define DRIVER_FILE "libfourdodbc.so"
#endif

#ifndef SQL_ATTR_APP_WCHAR_TYPE /* iODBC */
# define SQL_ATTR_APP_WCHAR_TYPE 1061
#endif
#define IODBC_UTF16 1
#define IODBC_UCS4 3

#if defined(__GNUC__)
# define PRINTF_LIKE(f, a) __attribute__((format(printf, f, a)))
#else
# define PRINTF_LIKE(f, a)
#endif

/* ---- util.c ---- */
#ifdef _WIN32
typedef CRITICAL_SECTION Mutex;
#else
typedef pthread_mutex_t Mutex;
#endif
void mutex_init(Mutex *m); /* recursive */
void mutex_free(Mutex *m);
void mutex_lock(Mutex *m);
bool mutex_trylock(Mutex *m);
void mutex_unlock(Mutex *m);

void *xcalloc(size_t count, size_t size); /* these abort the call, not the process: see oom() */
void *xrealloc(void *p, size_t size);
char *xstrdup(const char *s);
char *xstrndup(const char *s, size_t n);
int ascii_casecmp(const char *a, const char *b);
int ascii_ncasecmp(const char *a, const char *b, size_t n);

typedef struct {
	char *data; /* always terminated */
	size_t length, capacity;
} Str;
void str_add(Str *s, const char *data, size_t length);
void str_puts(Str *s, const char *text);
void str_printf(Str *s, const char *format, ...) PRINTF_LIKE(2, 3);

/* Conversions between UTF-8 and units of 2 or 4 bytes, unaligned. The results
 * are terminated and freed by the caller; bad input becomes U+FFFD and sets
 * *bad if that is not NULL. */
char *utf8_from_units(const void *units, size_t count, int width, size_t *length);
void *units_from_utf8(const char *text, size_t length, int width, size_t *count, bool *bad);
size_t units_length(const void *units, int width);
/* The character set of SQL_C_CHAR: UTF-8, or the ANSI code page on Windows. */
char *ansi_from_utf8(const char *text, size_t length, size_t *result);
char *utf8_from_ansi(const char *text, size_t length, size_t *result, bool *bad);

double parse_double(const char *text, char **end); /* '.' in every locale */
void format_double(double value, char *buffer, size_t size);

/* ---- handles.c ---- */
typedef struct {
	char sqlstate[6];
	SQLINTEGER native;
	char *message;
	SQLLEN row;
	SQLINTEGER column;
} DiagRec;

typedef struct {
	SQLSMALLINT type; /* SQL_HANDLE_... */
	SQLRETURN result; /* of the last call */
	DiagRec *diag;
	int diag_count;
} Head;

typedef struct Env Env;
typedef struct Dbc Dbc;
typedef struct Stmt Stmt;

struct Env {
	Head head;
	Mutex lock;
	Dbc *connections;
	SQLINTEGER odbc_version;
	int width; /* bytes in a wide character */
};

typedef struct {
	SQLSMALLINT type, concise_type, datetime_code;
	SQLULEN length; /* characters or bytes */
	SQLLEN octet_length;
	SQLLEN display_size;
	SQLSMALLINT precision, scale;
	SQLSMALLINT nullable;
	SQLSMALLINT parameter_type;
	SQLSMALLINT searchable;
	bool is_unsigned, autounique, length_unknown;
	char *name, *base_column, *base_table;
	const char *type_name;
	/* application descriptors */
	bool bound;
	SQLPOINTER data;
	SQLLEN *octet_length_ptr, *indicator_ptr;
} DescRec;

typedef enum { DESC_ARD, DESC_APD, DESC_IRD, DESC_IPD } DescKind;

typedef struct Desc {
	Head head;
	Dbc *dbc;
	Stmt *stmt; /* of an implicit descriptor */
	DescKind kind;
	bool explicitly_allocated;
	struct Desc *next; /* explicit ones of the connection */
	SQLULEN array_size;
	SQLUSMALLINT *array_status;
	SQLLEN *bind_offset;
	SQLINTEGER bind_type;
	SQLULEN *rows_processed;
	int count, capacity;
	DescRec *rec; /* rec[0] is column or parameter 1 */
} Desc;

typedef struct {
	char *dsn, *driver, *server, *user, *password, *image_types;
	char *ssl_mode, *ssl_ca, *ssl_cert, *ssl_key, *ssl_hostname;
	unsigned int port, connect_timeout, read_timeout, page_size, max_varchar;
	bool objects_as_json, translate_quotes, statement_rollback;
} Settings;

struct Dbc {
	Head head;
	Mutex lock; /* serialises everything below this handle */
	Env *env;
	Dbc *next;
	Stmt *statements;
	Desc *descriptors;
	FOURD *server; /* NULL before connecting */
	Settings settings;
	int width;
	bool width_is_known;
	bool autocommit, metadata_id;
	/* Transactions, however they were started. See execute_in_transaction(). */
	unsigned int depth; /* as the application sees it: more than 1 if it nests them itself */
	unsigned int unsettled; /* nested transactions that may or may not be open */
	bool has_changes; /* there is something to lose */
	bool transaction_failed; /* all is rolled back, and the application has not ended it yet */
	SQLLEN affected; /* rows changed by the application's last statement */
	bool was_sent; /* the last statement reached the server */
	SQLUINTEGER login_timeout, connection_timeout;
	bool has_login_timeout, has_connection_timeout;
	struct Columns *columns; /* lengths of Alpha fields, see catalog.c */
};

/* A value on its way from 4D or a catalogue result to the application. */
typedef enum { V_NULL, V_BOOL, V_INT, V_REAL, V_UTF16, V_UTF8, V_BINARY, V_DATE, V_TIME } ValueKind;
typedef struct {
	ValueKind kind;
	int64_t i; /* V_BOOL, V_INT; milliseconds for V_TIME */
	int size; /* bytes of a V_INT in the database */
	double r;
	const void *data;
	size_t length; /* units of 2 bytes for V_UTF16, otherwise bytes */
	int year;
	unsigned int month, day, ms; /* V_DATE */
} Value;

/* A parameter as it is sent. */
typedef enum { P_NULL, P_BOOL, P_INT, P_REAL, P_TEXT, P_BLOB, P_TIME } ParamKind;
typedef struct {
	ParamKind kind;
	int64_t i;
	double r;
	void *data; /* owned; UTF-16LE for P_TEXT */
	size_t length; /* units or bytes */
	bool is_character; /* declared as SQL_CHAR and the like */
} Param;

typedef struct {
	char *data; /* NULL until SQLPutData was called */
	size_t length;
	bool is_null, given;
	int parameter;
	SQLULEN row;
} LateParam;

typedef struct {
	const char *name;
	SQLSMALLINT type;
	int size;
} CatColumn;

typedef struct {
	int column_count;
	const CatColumn *columns;
	size_t row_count, capacity;
	struct CatCell { char *text; int64_t number; bool is_null; } *cells;
} Catalog;

typedef struct {
	size_t *offsets; /* of the question marks */
	int count;
} Marks;

struct Stmt {
	Head head;
	Dbc *dbc;
	Stmt *next;
	Desc *ard, *apd, *ird, *ipd;
	Desc own_ard, own_apd, own_ird, own_ipd;
	char *cursor_name;

	SQLULEN max_rows, max_length;
	bool noscan, metadata_id, no_data_wanted;

	char *sql; /* as it is sent, UTF-8 */
	Marks marks;
	bool prepared, described;
	bool objects_checked; /* ObjectsAsJSON has had its turn */
	bool lengths_checked;

	FOURD_RESULT *result;
	Catalog *catalog;
	bool cursor_open;
	SQLLEN row_count; /* -1 if there is none */
	SQLULEN position; /* rows fetched */
	bool on_row;

	struct {
		int column; /* 0 if there is none */
		SQLSMALLINT c_type;
		char *data;
		size_t length, offset;
		bool done;
	} piece; /* SQLGetData in parts */

	LateParam *late;
	int late_count, late_next; /* late_next is the one being filled, -1 before the first */
};

bool handle_register(void *handle, SQLSMALLINT type);
void handle_unregister(void *handle);
/* The handle if it is a live one of this type, else NULL. */
void *handle_check(SQLHANDLE handle, SQLSMALLINT type);
Head *handle_any(SQLSMALLINT type, SQLHANDLE handle);

void diag_clear(Head *head);
/* Adds a record; returns SQL_ERROR for the caller's convenience, or
 * SQL_SUCCESS_WITH_INFO if the SQLSTATE is a warning. */
SQLRETURN diag_add(Head *head, const char *sqlstate, SQLINTEGER native, const char *format, ...) PRINTF_LIKE(4, 5);
void diag_move(Head *from, Head *to);
void diag_locate(Head *head, SQLLEN row, SQLINTEGER column); /* of the last record */

SQLRETURN alloc_env(SQLHANDLE *out);
SQLRETURN alloc_dbc(Env *env, SQLHANDLE *out);
SQLRETURN alloc_stmt(Dbc *dbc, SQLHANDLE *out);
SQLRETURN alloc_desc(Dbc *dbc, SQLHANDLE *out);
SQLRETURN free_env(Env *env);
SQLRETURN free_dbc(Dbc *dbc);
void free_stmt(Stmt *s);
void free_desc(Desc *desc);
DescRec *desc_record(Desc *desc, int number); /* created if necessary */
void desc_clear(Desc *desc);
SQLRETURN desc_get_field(Desc *desc, SQLSMALLINT number, SQLSMALLINT field, SQLPOINTER value, SQLINTEGER size, SQLINTEGER *length);
SQLRETURN desc_set_field(Desc *desc, SQLSMALLINT number, SQLSMALLINT field, SQLPOINTER value, SQLINTEGER length);
SQLRETURN desc_copy(Desc *from, Desc *to);
void split_type(SQLSMALLINT concise, SQLSMALLINT *type, SQLSMALLINT *code);

/* Copies text to a wide buffer. `size` and the results are in units, or in
 * bytes for the functions that count those. Adds 01004 if it does not fit. */
SQLRETURN put_text(Head *head, int width, const char *text, SQLPOINTER buffer, SQLLEN size, SQLLEN *length, bool in_bytes);
int head_width(const Head *head);

/* ---- wire.c: all that is not in the library's public interface ---- */
SQLRETURN wire_connect(Dbc *dbc);
void wire_close(Dbc *dbc);
bool wire_is_connected(Dbc *dbc);
bool wire_is_alive(Dbc *dbc); /* also notices that the server hung up */
/* Runs a statement; on failure the error is in `head`, and NULL returned. */
FOURD_RESULT *wire_execute(Dbc *dbc, Head *head, const char *sql, const Param *params, int count);
int wire_next_row(Dbc *dbc, Head *head, FOURD_RESULT *result);
void wire_free_result(Dbc *dbc, FOURD_RESULT *result);
void wire_set_read_timeout(Dbc *dbc);
int wire_last_error(Dbc *dbc);
void wire_drop(Dbc *dbc); /* 4D rolls back whatever is open */
bool wire_control(Dbc *dbc, Head *head, const char *sql);

/* ---- connect.c ---- */
void settings_free(Settings *settings);
SQLRETURN connect_dsn(Dbc *dbc, const char *dsn, const char *user, const char *password);
SQLRETURN connect_string(Dbc *dbc, const char *text, SQLUSMALLINT completion, Str *completed);
SQLRETURN disconnect(Dbc *dbc);
SQLRETURN end_transaction(Dbc *dbc, SQLSMALLINT completion);
bool settle_transactions(Dbc *dbc, Head *head, bool commit);
void abandon_transaction(Dbc *dbc, Head *head);
SQLRETURN dbc_get_attribute(Dbc *dbc, SQLINTEGER attribute, SQLPOINTER value, SQLINTEGER size, SQLINTEGER *length);
SQLRETURN dbc_set_attribute(Dbc *dbc, SQLINTEGER attribute, SQLPOINTER value, SQLINTEGER length);

/* ---- escape.c ---- */
typedef enum { T_WORD, T_NAME, T_QUOTED, T_STRING, T_NUMBER, T_MARK, T_OTHER } TokenKind;
typedef struct {
	TokenKind kind;
	size_t start, end;
	int depth; /* of parentheses; "(" and ")" belong to the outside */
} Token;
typedef struct {
	Token *items;
	int count;
} Tokens;
Tokens tokenize(const char *sql);
bool token_is(const char *sql, const Token *token, const char *text);

/* From the application's SQL to 4D's. NULL if it cannot be: *state, *error. */
char *translate_sql(const char *sql, bool escapes, bool quotes, const char **state, char error[160]);
Marks find_marks(const char *sql);
bool is_select(const char *sql);
bool first_word_is(const char *sql, const char *word);
bool contains_word(const char *sql, const char *word); /* outside parentheses */
bool changes_many_rows(const char *sql); /* UPDATE, DELETE, INSERT of more than one row */
bool has_result_set(const char *sql); /* could have one */
char *limit_rows(const char *sql, unsigned long limit); /* NULL if not possible */

typedef struct {
	char *column, *table; /* NULL unless it is a plain column */
	char *alias;
	size_t start, end;
} SelectItem;
typedef struct {
	bool all; /* "*" and nothing else */
	SelectItem *items;
	int item_count;
	struct { char *name, *alias; } *tables;
	int table_count;
	size_t list_start, list_end;
} SelectList;
bool parse_select(const char *sql, SelectList *list);
void free_select(SelectList *list);

/* ---- statement.c ---- */
SQLRETURN stmt_prepare(Stmt *s, const char *sql);
SQLRETURN stmt_execute(Stmt *s);
SQLRETURN stmt_param_data(Stmt *s, SQLPOINTER *token);
SQLRETURN stmt_put_data(Stmt *s, SQLPOINTER data, SQLLEN length);
void stmt_cancel_late(Stmt *s);
void stmt_close(Stmt *s);
SQLRETURN stmt_describe(Stmt *s); /* makes sure that the IRD is filled in */
void stmt_find_lengths(Stmt *s);
void stmt_set_catalog(Stmt *s, Catalog *catalog);
SQLRETURN stmt_bind_parameter(Stmt *s, SQLUSMALLINT number, SQLSMALLINT io, SQLSMALLINT c_type, SQLSMALLINT sql_type,
	SQLULEN size, SQLSMALLINT digits, SQLPOINTER data, SQLLEN buffer_length, SQLLEN *indicator);
SQLRETURN stmt_get_attribute(Stmt *s, SQLINTEGER attribute, SQLPOINTER value, SQLINTEGER *length);
SQLRETURN stmt_set_attribute(Stmt *s, SQLINTEGER attribute, SQLPOINTER value);
SQLRETURN stmt_column_attribute(Stmt *s, SQLUSMALLINT column, SQLUSMALLINT field, SQLPOINTER text, SQLSMALLINT size,
	SQLSMALLINT *length, SQLLEN *number);

/* ---- fetch.c ---- */
void piece_clear(Stmt *s);
SQLRETURN stmt_bind_column(Stmt *s, SQLUSMALLINT number, SQLSMALLINT c_type, SQLPOINTER data, SQLLEN size, SQLLEN *indicator);
SQLRETURN stmt_fetch(Stmt *s);
SQLRETURN stmt_get_data(Stmt *s, SQLUSMALLINT number, SQLSMALLINT c_type, SQLPOINTER data, SQLLEN size, SQLLEN *indicator);

/* ---- convert.c ---- */
SQLSMALLINT default_c_type(SQLSMALLINT sql_type);
SQLLEN c_type_size(SQLSMALLINT c_type); /* 0 if it varies, -1 if there is no such type */
bool is_character_type(SQLSMALLINT sql_type);
bool is_binary_type(SQLSMALLINT sql_type);
/* Text and binary targets: the whole value in the target's encoding. */
bool is_stream_c_type(SQLSMALLINT c_type);
SQLRETURN value_to_stream(Stmt *s, const Value *value, SQLSMALLINT c_type, char **data, size_t *length);
SQLRETURN value_to_fixed(Stmt *s, const Value *value, SQLSMALLINT c_type, const DescRec *rec, SQLPOINTER target);
SQLRETURN param_from_c(Stmt *s, const DescRec *c, const DescRec *sql, const void *data, SQLLEN length, Param *out);
void param_free(Param *param);
bool param_as_number(const Param *text, Param *number); /* text that a program would write for a number */

/* ---- catalog.c ---- */
typedef struct {
	int fourd_type; /* DATA_TYPE in _USER_COLUMNS */
	const char *name; /* as in CREATE TABLE */
	SQLSMALLINT sql_type;
	int column_size, octet_length; /* 0: depends on the column */
	int decimal_digits, radix; /* -1: does not apply */
	const char *prefix, *suffix, *create_params;
	SQLSMALLINT searchable;
} FourdType;
const FourdType *type_of_wire(FOURD_TYPE type);
const FourdType *type_of_catalog(int fourd_type);
void catalog_free(Catalog *catalog);
void columns_free(struct Columns *columns);
/* Characters in an Alpha field; 0: no length, -1: no such column. */
int column_length(Dbc *dbc, const char *table, const char *column);
SQLRETURN catalog_tables(Stmt *s, const char *catalog, const char *schema, const char *table, const char *types);
SQLRETURN catalog_columns(Stmt *s, const char *table, const char *column);
SQLRETURN catalog_primary_keys(Stmt *s, const char *table);
SQLRETURN catalog_foreign_keys(Stmt *s, const char *primary, const char *foreign);
SQLRETURN catalog_statistics(Stmt *s, const char *table, bool unique_only);
SQLRETURN catalog_special_columns(Stmt *s, SQLUSMALLINT kind, const char *table, SQLUSMALLINT nullable);
SQLRETURN catalog_type_info(Stmt *s, SQLSMALLINT type);
typedef enum { EMPTY_PROCEDURES, EMPTY_PROCEDURE_COLUMNS, EMPTY_TABLE_PRIVILEGES, EMPTY_COLUMN_PRIVILEGES } EmptyKind;
SQLRETURN catalog_empty(Stmt *s, EmptyKind kind);
/* ODBC 2 programs know the date types by other numbers. */
SQLSMALLINT visible_type(const Dbc *dbc, SQLSMALLINT sql_type);

/* ---- info.c ---- */
SQLRETURN get_info(Dbc *dbc, SQLUSMALLINT type, SQLPOINTER value, SQLSMALLINT size, SQLSMALLINT *length);
SQLRETURN get_functions(Dbc *dbc, SQLUSMALLINT id, SQLUSMALLINT *supported);

#endif
