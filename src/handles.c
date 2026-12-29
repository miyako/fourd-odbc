/*
 * fourd-odbc - handles, diagnostics and descriptors.
 *
 * Copyright (c) 2026 Keisuke Miyako
 * SPDX-License-Identifier: MIT
 */
#include "driver.h"

#include <stdarg.h>

/* ------------------------------------------------------------------------ */
/* Which handles exist. A freed or foreign pointer must not even be read, so  */
/* the pointers themselves are kept in a hash table.                          */
/* ------------------------------------------------------------------------ */

typedef struct {
	void *handle;
	SQLSMALLINT type; /* 0: empty, -1: deleted */
} Slot;

static Slot *slots;
static size_t slot_count, slots_used;
#ifdef _WIN32
static SRWLOCK slots_lock = SRWLOCK_INIT;
# define LOCK_SLOTS() AcquireSRWLockExclusive(&slots_lock)
# define UNLOCK_SLOTS() ReleaseSRWLockExclusive(&slots_lock)
#else
static pthread_mutex_t slots_lock = PTHREAD_MUTEX_INITIALIZER;
# define LOCK_SLOTS() pthread_mutex_lock(&slots_lock)
# define UNLOCK_SLOTS() pthread_mutex_unlock(&slots_lock)
#endif

static Slot *find_slot(const void *handle)
{
	size_t i;

	if (!slot_count) {
		return NULL;
	}
	i = ((uintptr_t)handle >> 4) * 2654435761u % slot_count;
	while (slots[i].type) {
		if (slots[i].type > 0 && slots[i].handle == handle) {
			return &slots[i];
		}
		i = (i + 1) % slot_count;
	}
	return &slots[i];
}

bool handle_register(void *handle, SQLSMALLINT type)
{
	Slot *slot;
	bool ok = true;

	LOCK_SLOTS();
	if ((slots_used + 1) * 2 > slot_count) {
		Slot *old = slots;
		size_t old_count = slot_count, i, live = 0;

		for (i = 0; i < old_count; i++) {
			live += old[i].type > 0;
		}
		slot_count = live * 4 < 64 ? 64 : live * 4;
		slots = calloc(slot_count, sizeof(*slots));
		slots_used = 0;
		if (!slots) {
			slots = old;
			slot_count = old_count;
			ok = false;
		} else {
			for (i = 0; i < old_count; i++) {
				if (old[i].type > 0) {
					*find_slot(old[i].handle) = old[i];
					slots_used++;
				}
			}
			free(old);
		}
	}
	if (ok) {
		slot = find_slot(handle);
		slot->handle = handle;
		slot->type = type;
		slots_used++;
	}
	UNLOCK_SLOTS();
	return ok;
}

void handle_unregister(void *handle)
{
	Slot *slot;

	LOCK_SLOTS();
	slot = find_slot(handle);
	if (slot && slot->type > 0) {
		slot->type = -1;
		slot->handle = NULL;
	}
	UNLOCK_SLOTS();
}

void *handle_check(SQLHANDLE handle, SQLSMALLINT type)
{
	Slot *slot;
	bool ok;

	if (!handle) {
		return NULL;
	}
	LOCK_SLOTS();
	slot = find_slot(handle);
	ok = slot && slot->type == type;
	UNLOCK_SLOTS();
	return ok ? handle : NULL;
}

Head *handle_any(SQLSMALLINT type, SQLHANDLE handle)
{
	/* The head comes first in all of them. */
	return type >= SQL_HANDLE_ENV && type <= SQL_HANDLE_DESC ? handle_check(handle, type) : NULL;
}

int head_width(const Head *head)
{
	switch (head->type) {
		case SQL_HANDLE_ENV: return ((const Env *)head)->width;
		case SQL_HANDLE_DBC: return ((const Dbc *)head)->width;
		case SQL_HANDLE_STMT: return ((const Stmt *)head)->dbc->width;
		default: return ((const Desc *)head)->dbc->width;
	}
}

/* ------------------------------------------------------------------------ */
/* Diagnostics                                                              */
/* ------------------------------------------------------------------------ */

void diag_clear(Head *head)
{
	int i;

	for (i = 0; i < head->diag_count; i++) {
		free(head->diag[i].message);
	}
	free(head->diag);
	head->diag = NULL;
	head->diag_count = 0;
}

SQLRETURN diag_add(Head *head, const char *sqlstate, SQLINTEGER native, const char *format, ...)
{
	bool warning = strncmp(sqlstate, "01", 2) == 0;
	char text[ERROR_STRING_LENGTH + 256];
	DiagRec *rec;
	va_list args;
	int at = head->diag_count;

	if (head->diag_count >= 100) { /* a million truncated rows need no million records */
		return warning ? SQL_SUCCESS_WITH_INFO : SQL_ERROR;
	}
	va_start(args, format);
	vsnprintf(text, sizeof(text), format, args);
	va_end(args);
	head->diag = xrealloc(head->diag, (size_t)(head->diag_count + 1) * sizeof(*rec));
	if (!warning) { /* errors come before warnings */
		for (at = 0; at < head->diag_count && strncmp(head->diag[at].sqlstate, "01", 2) != 0; at++) {
		}
		memmove(head->diag + at + 1, head->diag + at, (size_t)(head->diag_count - at) * sizeof(*rec));
	}
	head->diag_count++;
	rec = &head->diag[at];
	memset(rec, 0, sizeof(*rec));
	snprintf(rec->sqlstate, sizeof(rec->sqlstate), "%s", sqlstate);
	rec->native = native;
	rec->row = SQL_NO_ROW_NUMBER;
	rec->column = SQL_NO_COLUMN_NUMBER;
	rec->message = xcalloc(strlen(text) + 32, 1);
	snprintf(rec->message, strlen(text) + 32, "[fourd-odbc]%s%s", text[0] == '[' ? "" : " ", text);
	return warning ? SQL_SUCCESS_WITH_INFO : SQL_ERROR;
}

void diag_move(Head *from, Head *to)
{
	int i;

	for (i = 0; i < from->diag_count; i++) {
		DiagRec *rec = &from->diag[i];
		const char *text = rec->message + strlen("[fourd-odbc]");

		diag_add(to, rec->sqlstate, rec->native, "%s", text + (*text == ' '));
	}
	diag_clear(from);
}

void diag_locate(Head *head, SQLLEN row, SQLINTEGER column)
{
	int i;

	/* The records without a place are those that were just added. */
	for (i = 0; i < head->diag_count; i++) {
		if (head->diag[i].row == SQL_NO_ROW_NUMBER) {
			head->diag[i].row = row;
			if (column) {
				head->diag[i].column = column;
			}
		}
	}
}

SQLRETURN put_text(Head *head, int width, const char *text, SQLPOINTER buffer, SQLLEN size, SQLLEN *length, bool in_bytes)
{
	size_t count = 0, capacity, copy;
	unsigned char *units;
	bool truncated = false;

	if (!text) {
		text = "";
	}
	units = units_from_utf8(text, strlen(text), width, &count, NULL);
	if (!units) {
		return head ? diag_add(head, "HY001", 0, "Out of memory") : SQL_ERROR;
	}
	if (size < 0) {
		free(units);
		return head ? diag_add(head, "HY090", 0, "Invalid buffer length") : SQL_ERROR;
	}
	capacity = (size_t)size / (in_bytes ? (size_t)width : 1);
	if (buffer) {
		if (capacity) {
			copy = count < capacity ? count : capacity - 1;
			memcpy(buffer, units, copy * (size_t)width);
			memset((char *)buffer + copy * (size_t)width, 0, (size_t)width);
		}
		truncated = count >= capacity;
	}
	free(units);
	if (length) {
		*length = (SQLLEN)(count * (in_bytes ? (size_t)width : 1));
	}
	if (truncated) {
		return head ? diag_add(head, "01004", 0, "The text was truncated") : SQL_SUCCESS_WITH_INFO;
	}
	return SQL_SUCCESS;
}

/* ------------------------------------------------------------------------ */
/* Allocation                                                               */
/* ------------------------------------------------------------------------ */

SQLRETURN alloc_env(SQLHANDLE *out)
{
	Env *env = calloc(1, sizeof(*env));

	if (!env || !handle_register(env, SQL_HANDLE_ENV)) {
		free(env);
		return SQL_ERROR;
	}
	env->head.type = SQL_HANDLE_ENV;
	env->odbc_version = SQL_OV_ODBC3;
	env->width = 2;
	mutex_init(&env->lock);
	*out = env;
	return SQL_SUCCESS;
}

SQLRETURN free_env(Env *env)
{
	if (env->connections) {
		return diag_add(&env->head, "HY010", 0, "The environment still has connections");
	}
	handle_unregister(env);
	diag_clear(&env->head);
	mutex_free(&env->lock);
	free(env);
	return SQL_SUCCESS;
}

SQLRETURN alloc_dbc(Env *env, SQLHANDLE *out)
{
	Dbc *dbc = calloc(1, sizeof(*dbc));

	if (!dbc || !handle_register(dbc, SQL_HANDLE_DBC)) {
		free(dbc);
		return diag_add(&env->head, "HY001", 0, "Out of memory");
	}
	dbc->head.type = SQL_HANDLE_DBC;
	dbc->env = env;
	dbc->width = env->width;
	dbc->autocommit = true;
	mutex_init(&dbc->lock);
	dbc->next = env->connections;
	env->connections = dbc;
	*out = dbc;
	return SQL_SUCCESS;
}

SQLRETURN free_dbc(Dbc *dbc)
{
	Dbc **link;

	if (dbc->server) {
		return diag_add(&dbc->head, "HY010", 0, "The connection is still open");
	}
	mutex_lock(&dbc->env->lock);
	for (link = &dbc->env->connections; *link; link = &(*link)->next) {
		if (*link == dbc) {
			*link = dbc->next;
			break;
		}
	}
	mutex_unlock(&dbc->env->lock);
	handle_unregister(dbc);
	settings_free(&dbc->settings);
	columns_free(dbc->columns);
	diag_clear(&dbc->head);
	mutex_free(&dbc->lock);
	free(dbc);
	return SQL_SUCCESS;
}

static void init_desc(Desc *desc, Dbc *dbc, Stmt *s, DescKind kind)
{
	desc->head.type = SQL_HANDLE_DESC;
	desc->dbc = dbc;
	desc->stmt = s;
	desc->kind = kind;
	desc->array_size = 1;
	desc->bind_type = SQL_BIND_BY_COLUMN;
	handle_register(desc, SQL_HANDLE_DESC);
}

SQLRETURN alloc_stmt(Dbc *dbc, SQLHANDLE *out)
{
	static unsigned int counter;
	Stmt *s = calloc(1, sizeof(*s));
	char name[32];

	if (!s || !handle_register(s, SQL_HANDLE_STMT)) {
		free(s);
		return diag_add(&dbc->head, "HY001", 0, "Out of memory");
	}
	s->head.type = SQL_HANDLE_STMT;
	s->dbc = dbc;
	s->row_count = -1;
	s->late_next = -1;
	s->metadata_id = dbc->metadata_id;
	init_desc(&s->own_ard, dbc, s, DESC_ARD);
	init_desc(&s->own_apd, dbc, s, DESC_APD);
	init_desc(&s->own_ird, dbc, s, DESC_IRD);
	init_desc(&s->own_ipd, dbc, s, DESC_IPD);
	s->ard = &s->own_ard;
	s->apd = &s->own_apd;
	s->ird = &s->own_ird;
	s->ipd = &s->own_ipd;
	snprintf(name, sizeof(name), "SQL_CUR%u", ++counter);
	s->cursor_name = xstrdup(name);
	s->next = dbc->statements;
	dbc->statements = s;
	*out = s;
	return SQL_SUCCESS;
}

static void end_desc(Desc *desc)
{
	handle_unregister(desc);
	desc_clear(desc);
	diag_clear(&desc->head);
}

void free_stmt(Stmt *s)
{
	Stmt **link;

	stmt_close(s);
	stmt_cancel_late(s);
	for (link = &s->dbc->statements; *link; link = &(*link)->next) {
		if (*link == s) {
			*link = s->next;
			break;
		}
	}
	handle_unregister(s);
	end_desc(&s->own_ard);
	end_desc(&s->own_apd);
	end_desc(&s->own_ird);
	end_desc(&s->own_ipd);
	free(s->cursor_name);
	free(s->sql);
	free(s->marks.offsets);
	diag_clear(&s->head);
	free(s);
}

SQLRETURN alloc_desc(Dbc *dbc, SQLHANDLE *out)
{
	Desc *desc = calloc(1, sizeof(*desc));

	if (!desc) {
		return diag_add(&dbc->head, "HY001", 0, "Out of memory");
	}
	init_desc(desc, dbc, NULL, DESC_ARD);
	desc->explicitly_allocated = true;
	desc->next = dbc->descriptors;
	dbc->descriptors = desc;
	*out = desc;
	return SQL_SUCCESS;
}

void free_desc(Desc *desc)
{
	Desc **link;
	Stmt *s;

	/* Statements that used it go back to their own. */
	for (s = desc->dbc->statements; s; s = s->next) {
		if (s->ard == desc) {
			s->ard = &s->own_ard;
		}
		if (s->apd == desc) {
			s->apd = &s->own_apd;
		}
	}
	for (link = &desc->dbc->descriptors; *link; link = &(*link)->next) {
		if (*link == desc) {
			*link = desc->next;
			break;
		}
	}
	end_desc(desc);
	free(desc);
}

/* ------------------------------------------------------------------------ */
/* Descriptors                                                              */
/* ------------------------------------------------------------------------ */

static void clear_record(DescRec *rec)
{
	free(rec->name);
	free(rec->base_column);
	free(rec->base_table);
	memset(rec, 0, sizeof(*rec));
}

static void set_count(Desc *desc, int count)
{
	int i;

	for (i = count; i < desc->count; i++) {
		clear_record(&desc->rec[i]);
	}
	if (count > desc->capacity) {
		int capacity = count < 16 ? 16 : count + count / 2;

		desc->rec = xrealloc(desc->rec, (size_t)capacity * sizeof(DescRec));
		memset(desc->rec + desc->capacity, 0, (size_t)(capacity - desc->capacity) * sizeof(DescRec));
		desc->capacity = capacity;
	}
	for (i = desc->count; i < count; i++) {
		DescRec *rec = &desc->rec[i];

		memset(rec, 0, sizeof(*rec));
		rec->type = rec->concise_type = desc->kind == DESC_IPD ? 0 : SQL_C_DEFAULT;
		rec->parameter_type = SQL_PARAM_INPUT;
		rec->nullable = SQL_NULLABLE;
	}
	desc->count = count;
}

void desc_clear(Desc *desc)
{
	set_count(desc, 0);
	free(desc->rec);
	desc->rec = NULL;
	desc->capacity = 0;
}

DescRec *desc_record(Desc *desc, int number)
{
	if (number > desc->count) {
		set_count(desc, number);
	}
	return &desc->rec[number - 1];
}

void split_type(SQLSMALLINT concise, SQLSMALLINT *type, SQLSMALLINT *code)
{
	*type = concise;
	*code = 0;
	if (concise >= SQL_TYPE_DATE && concise <= SQL_TYPE_TIMESTAMP) {
		*type = SQL_DATETIME;
		*code = (SQLSMALLINT)(concise - SQL_TYPE_DATE + SQL_CODE_DATE);
	} else if (concise >= SQL_INTERVAL_YEAR && concise <= SQL_INTERVAL_MINUTE_TO_SECOND) {
		*type = SQL_INTERVAL;
		*code = (SQLSMALLINT)(concise - 100);
	}
}

static SQLRETURN put_number(SQLPOINTER value, SQLINTEGER *length, SQLLEN number, size_t size)
{
	if (value) {
		switch (size) {
			case 2: { SQLSMALLINT v = (SQLSMALLINT)number; memcpy(value, &v, 2); break; }
			case 4: { SQLINTEGER v = (SQLINTEGER)number; memcpy(value, &v, 4); break; }
			default: memcpy(value, &number, sizeof(number));
		}
	}
	if (length) {
		*length = (SQLINTEGER)size;
	}
	return SQL_SUCCESS;
}

SQLRETURN desc_get_field(Desc *desc, SQLSMALLINT number, SQLSMALLINT field, SQLPOINTER value, SQLINTEGER size, SQLINTEGER *length)
{
	bool implementation = desc->kind == DESC_IRD || desc->kind == DESC_IPD;
	const DescRec *rec;
	SQLPOINTER pointer;
	SQLSMALLINT type, code;

	if (desc->kind == DESC_IRD && field != SQL_DESC_ALLOC_TYPE && field != SQL_DESC_ARRAY_STATUS_PTR
			&& field != SQL_DESC_ROWS_PROCESSED_PTR) {
		SQLRETURN rc = stmt_describe(desc->stmt);

		if (!SQL_SUCCEEDED(rc)) {
			return diag_add(&desc->head, "HY007", 0, "The statement has not been executed");
		}
		stmt_find_lengths(desc->stmt);
	}
#define POINTER(p) do { \
		pointer = (SQLPOINTER)(p); \
		if (value) { memcpy(value, &pointer, sizeof(pointer)); } \
		if (length) { *length = SQL_IS_POINTER; } \
		return SQL_SUCCESS; \
	} while (0)
	switch (field) {
		case SQL_DESC_ALLOC_TYPE:
			return put_number(value, length, desc->explicitly_allocated ? SQL_DESC_ALLOC_USER : SQL_DESC_ALLOC_AUTO, 2);
		case SQL_DESC_ARRAY_SIZE:
			return put_number(value, length, (SQLLEN)desc->array_size, sizeof(SQLULEN));
		case SQL_DESC_ARRAY_STATUS_PTR:
			POINTER(desc->array_status);
		case SQL_DESC_BIND_OFFSET_PTR:
			POINTER(desc->bind_offset);
		case SQL_DESC_BIND_TYPE:
			return put_number(value, length, desc->bind_type, 4);
		case SQL_DESC_COUNT:
			return put_number(value, length, desc->count, 2);
		case SQL_DESC_ROWS_PROCESSED_PTR:
			POINTER(desc->rows_processed);
		default:
			break;
	}
	if (number < 1) {
		return diag_add(&desc->head, "07009", 0, "Invalid descriptor index");
	}
	if (number > desc->count) {
		return SQL_NO_DATA;
	}
	rec = &desc->rec[number - 1];
#define PUT_TEXT(t) do { \
		SQLLEN n = 0; \
		SQLRETURN rc = put_text(&desc->head, desc->dbc->width, (t), value, size, &n, true); \
		if (length) { *length = (SQLINTEGER)n; } \
		return rc; \
	} while (0)
	split_type(implementation ? visible_type(desc->dbc, rec->concise_type) : rec->concise_type, &type, &code);
	switch (field) {
		case SQL_DESC_TYPE:
			return put_number(value, length, type, 2);
		case SQL_DESC_CONCISE_TYPE:
			return put_number(value, length, implementation ? visible_type(desc->dbc, rec->concise_type) : rec->concise_type, 2);
		case SQL_DESC_DATETIME_INTERVAL_CODE:
			return put_number(value, length, code, 2);
		case SQL_DESC_DATETIME_INTERVAL_PRECISION:
			return put_number(value, length, 0, 4);
		case SQL_DESC_LENGTH:
			return put_number(value, length, (SQLLEN)rec->length, sizeof(SQLULEN));
		case SQL_DESC_OCTET_LENGTH:
			return put_number(value, length, rec->octet_length, sizeof(SQLLEN));
		case SQL_DESC_PRECISION:
			return put_number(value, length, rec->precision, 2);
		case SQL_DESC_SCALE:
			return put_number(value, length, rec->scale, 2);
		case SQL_DESC_NULLABLE:
			return put_number(value, length, rec->nullable, 2);
		case SQL_DESC_PARAMETER_TYPE:
			return put_number(value, length, rec->parameter_type, 2);
		case SQL_DESC_DATA_PTR:
			POINTER(rec->data);
		case SQL_DESC_OCTET_LENGTH_PTR:
			POINTER(rec->octet_length_ptr);
		case SQL_DESC_INDICATOR_PTR:
			POINTER(rec->indicator_ptr);
		case SQL_DESC_AUTO_UNIQUE_VALUE:
			return put_number(value, length, rec->autounique, 4);
		case SQL_DESC_CASE_SENSITIVE:
			return put_number(value, length, is_character_type(rec->concise_type), 4);
		case SQL_DESC_DISPLAY_SIZE:
			return put_number(value, length, rec->display_size, sizeof(SQLLEN));
		case SQL_DESC_FIXED_PREC_SCALE:
			return put_number(value, length, SQL_FALSE, 2);
		case SQL_DESC_NUM_PREC_RADIX:
			return put_number(value, length, rec->concise_type == SQL_DOUBLE ? 2
				: rec->concise_type == SQL_INTEGER || rec->concise_type == SQL_SMALLINT || rec->concise_type == SQL_BIGINT ? 10 : 0, 4);
		case SQL_DESC_ROWVER:
			return put_number(value, length, SQL_FALSE, 2);
		case SQL_DESC_SEARCHABLE:
			return put_number(value, length, rec->searchable, 2);
		case SQL_DESC_UNNAMED:
			return put_number(value, length, rec->name && *rec->name ? SQL_NAMED : SQL_UNNAMED, 2);
		case SQL_DESC_UNSIGNED:
			return put_number(value, length, rec->is_unsigned, 2);
		case SQL_DESC_UPDATABLE:
			return put_number(value, length, SQL_ATTR_READONLY, 2);
		case SQL_DESC_NAME:
		case SQL_DESC_LABEL:
			PUT_TEXT(rec->name);
		case SQL_DESC_BASE_COLUMN_NAME:
			PUT_TEXT(rec->base_column);
		case SQL_DESC_BASE_TABLE_NAME:
		case SQL_DESC_TABLE_NAME:
			PUT_TEXT(rec->base_table);
		case SQL_DESC_CATALOG_NAME:
		case SQL_DESC_SCHEMA_NAME:
			PUT_TEXT("");
		case SQL_DESC_TYPE_NAME:
		case SQL_DESC_LOCAL_TYPE_NAME:
			PUT_TEXT(rec->type_name);
		case SQL_DESC_LITERAL_PREFIX:
		case SQL_DESC_LITERAL_SUFFIX:
			PUT_TEXT(is_character_type(rec->concise_type) || type == SQL_DATETIME ? "'"
				: !is_binary_type(rec->concise_type) ? "" : field == SQL_DESC_LITERAL_PREFIX ? "X'" : "'");
		default:
			return diag_add(&desc->head, "HY091", 0, "Invalid descriptor field %d", field);
	}
#undef PUT_TEXT
#undef POINTER
}

SQLRETURN desc_set_field(Desc *desc, SQLSMALLINT number, SQLSMALLINT field, SQLPOINTER value, SQLINTEGER length)
{
	SQLLEN n = (SQLLEN)(intptr_t)value;
	DescRec *rec;

	(void)length;
	if (desc->kind == DESC_IRD && field != SQL_DESC_ARRAY_STATUS_PTR && field != SQL_DESC_ROWS_PROCESSED_PTR) {
		return diag_add(&desc->head, "HY016", 0, "Cannot modify an implementation row descriptor");
	}
	switch (field) {
		case SQL_DESC_ARRAY_SIZE:
			if (n < 1) {
				return diag_add(&desc->head, "HY024", 0, "The array size must be at least 1");
			}
			desc->array_size = (SQLULEN)n;
			return SQL_SUCCESS;
		case SQL_DESC_ARRAY_STATUS_PTR:
			desc->array_status = value;
			return SQL_SUCCESS;
		case SQL_DESC_BIND_OFFSET_PTR:
			desc->bind_offset = value;
			return SQL_SUCCESS;
		case SQL_DESC_BIND_TYPE:
			desc->bind_type = (SQLINTEGER)n;
			return SQL_SUCCESS;
		case SQL_DESC_ROWS_PROCESSED_PTR:
			desc->rows_processed = value;
			return SQL_SUCCESS;
		case SQL_DESC_COUNT:
			if (n < 0 || n > INT16_MAX) {
				return diag_add(&desc->head, "07009", 0, "Invalid descriptor count");
			}
			set_count(desc, (int)n);
			return SQL_SUCCESS;
		default:
			break;
	}
	if (number < 1) {
		return diag_add(&desc->head, number ? "07009" : "HYC00", 0, "Invalid descriptor index; there are no bookmarks");
	}
	rec = desc_record(desc, number);
	switch (field) {
		case SQL_DESC_TYPE:
		case SQL_DESC_CONCISE_TYPE:
			rec->concise_type = (SQLSMALLINT)n;
			split_type(rec->concise_type, &rec->type, &rec->datetime_code);
			if (rec->type == SQL_C_NUMERIC) {
				rec->precision = 38;
				rec->scale = 0;
			}
			break;
		case SQL_DESC_DATETIME_INTERVAL_CODE:
			rec->datetime_code = (SQLSMALLINT)n;
			if (rec->type == SQL_DATETIME && n >= SQL_CODE_DATE && n <= SQL_CODE_TIMESTAMP) {
				rec->concise_type = (SQLSMALLINT)(SQL_TYPE_DATE + n - SQL_CODE_DATE);
			}
			break;
		case SQL_DESC_LENGTH: rec->length = (SQLULEN)n; break;
		case SQL_DESC_OCTET_LENGTH: rec->octet_length = n; break;
		case SQL_DESC_PRECISION: rec->precision = (SQLSMALLINT)n; break;
		case SQL_DESC_SCALE: rec->scale = (SQLSMALLINT)n; break;
		case SQL_DESC_OCTET_LENGTH_PTR: rec->octet_length_ptr = value; return SQL_SUCCESS;
		case SQL_DESC_INDICATOR_PTR: rec->indicator_ptr = value; return SQL_SUCCESS;
		case SQL_DESC_DATA_PTR:
			rec->data = value;
			if (desc->kind != DESC_IPD) {
				/* A parameter can be bound by its indicator alone, for a NULL. */
				rec->bound = value != NULL || (desc->kind == DESC_APD && (rec->indicator_ptr || rec->octet_length_ptr));
			}
			return SQL_SUCCESS;
		case SQL_DESC_PARAMETER_TYPE:
			if (n != SQL_PARAM_INPUT) {
				return diag_add(&desc->head, "HYC00", 0, "4D has input parameters only");
			}
			break;
		case SQL_DESC_NAME: /* parameters have no names in 4D; the name of one is only a remark */
		case SQL_DESC_UNNAMED:
		case SQL_DESC_NUM_PREC_RADIX:
		case SQL_DESC_DATETIME_INTERVAL_PRECISION:
			return SQL_SUCCESS;
		default:
			return diag_add(&desc->head, "HY091", 0, "Invalid descriptor field %d", field);
	}
	if (desc->kind != DESC_IPD) {
		rec->bound = false; /* as the standard has it, until SQL_DESC_DATA_PTR is set */
	}
	return SQL_SUCCESS;
}

SQLRETURN desc_copy(Desc *from, Desc *to)
{
	int i;

	if (to->kind == DESC_IRD) {
		return diag_add(&to->head, "HY016", 0, "Cannot modify an implementation row descriptor");
	}
	if (from == to) {
		return SQL_SUCCESS;
	}
	set_count(to, 0);
	set_count(to, from->count);
	for (i = 0; i < from->count; i++) {
		to->rec[i] = from->rec[i];
		to->rec[i].name = xstrdup(from->rec[i].name);
		to->rec[i].base_column = xstrdup(from->rec[i].base_column);
		to->rec[i].base_table = xstrdup(from->rec[i].base_table);
	}
	to->array_size = from->array_size;
	to->array_status = from->array_status;
	to->bind_offset = from->bind_offset;
	to->bind_type = from->bind_type;
	to->rows_processed = from->rows_processed;
	return SQL_SUCCESS;
}
