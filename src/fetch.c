/*
 * fourd-odbc - rows and their values.
 *
 * Copyright (c) 2026 Keisuke Miyako
 * SPDX-License-Identifier: MIT
 */
#include "driver.h"

void piece_clear(Stmt *s)
{
	free(s->piece.data);
	memset(&s->piece, 0, sizeof(s->piece));
}

SQLRETURN stmt_bind_column(Stmt *s, SQLUSMALLINT number, SQLSMALLINT c_type, SQLPOINTER data, SQLLEN size, SQLLEN *indicator)
{
	DescRec *rec;

	if (number < 1 || number > INT16_MAX) {
		return diag_add(&s->head, "07009", 0, "Invalid column number; there are no bookmarks");
	}
	if (c_type_size(c_type) < 0) {
		return diag_add(&s->head, "HY003", 0, "Unsupported C type %d", c_type);
	}
	if (size < 0) {
		return diag_add(&s->head, "HY090", 0, "Invalid buffer length");
	}
	if (!data && number > s->ard->count) {
		return SQL_SUCCESS;
	}
	rec = desc_record(s->ard, number);
	rec->concise_type = c_type;
	split_type(c_type, &rec->type, &rec->datetime_code);
	rec->octet_length = size;
	rec->data = data;
	rec->octet_length_ptr = rec->indicator_ptr = indicator;
	rec->precision = 38;
	rec->scale = 0;
	rec->bound = data != NULL;
	return SQL_SUCCESS;
}

/* 1: on a row, 0: no more, -1: failed */
static int next_row(Stmt *s)
{
	int status;

	if (s->max_rows && s->position >= s->max_rows) {
		return 0;
	}
	if (s->catalog) {
		status = s->position < s->catalog->row_count;
	} else {
		status = wire_next_row(s->dbc, &s->head, s->result);
	}
	if (status > 0) {
		s->position++;
	}
	return status;
}

static SQLRETURN read_value(Stmt *s, int column, Value *v)
{
	unsigned int index = (unsigned int)column - 1;
	void *field;

	memset(v, 0, sizeof(*v));
	if (s->catalog) {
		const struct CatCell *cell = &s->catalog->cells[(s->position - 1) * (size_t)s->catalog->column_count + index];
		SQLSMALLINT type = s->catalog->columns[index].type;

		if (cell->is_null) {
			v->kind = V_NULL;
		} else if (type == SQL_WVARCHAR) {
			v->kind = V_UTF8;
			v->data = cell->text;
			v->length = strlen(cell->text);
		} else {
			v->kind = V_INT;
			v->i = cell->number;
			v->size = type == SQL_SMALLINT ? 2 : 4;
		}
		return SQL_SUCCESS;
	}
	field = fourd_field_is_null(s->result, index) ? NULL : fourd_field(s->result, index);
	if (!field) {
		return SQL_SUCCESS;
	}
	switch (fourd_get_column_type(s->result, index)) {
		case VK_BOOLEAN:
			v->kind = V_BOOL;
			v->i = *(FOURD_BOOLEAN *)field != 0;
			break;
		case VK_BYTE:
		case VK_WORD:
			v->kind = V_INT;
			v->i = *(FOURD_WORD *)field;
			v->size = 2;
			break;
		case VK_LONG:
			v->kind = V_INT;
			v->i = *(FOURD_LONG *)field;
			v->size = 4;
			break;
		case VK_LONG8:
			v->kind = V_INT;
			v->i = *(FOURD_LONG8 *)field;
			v->size = 8;
			break;
		case VK_REAL:
			v->kind = V_REAL;
			v->r = *(FOURD_REAL *)field;
			break;
		case VK_TIME:
		case VK_TIMESTAMP: {
			const FOURD_TIMESTAMP *date = field;

			if (!date->year && !date->mounth && !date->day) {
				break; /* 4D's empty date */
			}
			v->kind = V_DATE;
			v->year = date->year;
			v->month = (unsigned char)date->mounth;
			v->day = (unsigned char)date->day;
			v->ms = date->milli;
			break;
		}
		case VK_DURATION:
			v->kind = V_TIME;
			v->i = *(FOURD_DURATION *)field;
			break;
		case VK_STRING:
		case VK_TEXT:
			v->kind = V_UTF16;
			v->data = ((FOURD_STRING *)field)->data;
			v->length = (size_t)((FOURD_STRING *)field)->length;
			break;
		case VK_BLOB:
		case VK_IMAGE:
		case VK_BLOB_OBJ:
			v->kind = V_BINARY;
			v->data = ((FOURD_BLOB *)field)->data;
			v->length = (size_t)((FOURD_BLOB *)field)->length;
			break;
		default:
			return diag_add(&s->head, "HYC00", 0, "4D's FLOAT type is not supported here; use CAST([column] AS REAL)");
	}
	return SQL_SUCCESS;
}

/* Copies what fits of a text or binary value, and terminates text. Returns how
 * many bytes were copied; *all says whether nothing is left. */
static size_t copy_part(Stmt *s, SQLSMALLINT c_type, const char *data, size_t length, SQLPOINTER target, SQLLEN size, bool *all)
{
	size_t unit = c_type == SQL_C_WCHAR ? (size_t)s->dbc->width : 1;
	size_t terminator = c_type == SQL_C_BINARY ? 0 : unit;
	size_t room = target && size > 0 ? (size_t)size : 0;
	size_t copy;

	*all = length + terminator <= room;
	if (room < terminator) {
		return 0;
	}
	copy = *all ? length : (room - terminator) / unit * unit;
	if (copy) {
		memcpy(target, data, copy);
	}
	if (terminator && room) {
		memset((char *)target + copy, 0, terminator);
	}
	return copy;
}

static SQLRETURN put_null(Stmt *s, SQLLEN *indicator)
{
	SQLLEN null = SQL_NULL_DATA;

	if (!indicator) {
		return diag_add(&s->head, "22002", 0, "The value is NULL and there is no indicator to say so");
	}
	memcpy(indicator, &null, sizeof(null));
	return SQL_SUCCESS;
}

static size_t apply_max_length(const Stmt *s, SQLSMALLINT c_type, size_t length)
{
	size_t unit = c_type == SQL_C_WCHAR ? (size_t)s->dbc->width : 1;

	return s->max_length && length > s->max_length * unit ? s->max_length * unit : length;
}

static SQLRETURN fill_column(Stmt *s, int column, const DescRec *rec, SQLULEN row)
{
	SQLSMALLINT c_type = rec->concise_type == SQL_C_DEFAULT ? default_c_type(s->ird->rec[column - 1].concise_type) : rec->concise_type;
	SQLLEN offset = s->ard->bind_offset ? *s->ard->bind_offset : 0;
	SQLLEN fixed = c_type_size(c_type);
	SQLLEN length_step = s->ard->bind_type ? s->ard->bind_type : (SQLLEN)sizeof(SQLLEN);
	char *target = (char *)rec->data + offset + (SQLLEN)row * (s->ard->bind_type ? s->ard->bind_type : fixed ? fixed : rec->octet_length);
	SQLLEN *indicator = rec->indicator_ptr ? (SQLLEN *)((char *)rec->indicator_ptr + offset + (SQLLEN)row * length_step) : NULL;
	SQLLEN *octets = rec->octet_length_ptr ? (SQLLEN *)((char *)rec->octet_length_ptr + offset + (SQLLEN)row * length_step) : NULL;
	SQLLEN total = fixed;
	SQLRETURN rc;
	Value v;

	rc = read_value(s, column, &v);
	if (!SQL_SUCCEEDED(rc)) {
		return rc;
	}
	if (v.kind == V_NULL) {
		return put_null(s, indicator);
	}
	if (is_stream_c_type(c_type)) {
		size_t length;
		char *data;
		bool all;

		rc = value_to_stream(s, &v, c_type, &data, &length);
		if (!SQL_SUCCEEDED(rc)) {
			return rc;
		}
		length = apply_max_length(s, c_type, length);
		copy_part(s, c_type, data, length, target, rec->octet_length, &all);
		free(data);
		total = (SQLLEN)length;
		if (!all) {
			rc = diag_add(&s->head, "01004", 0, "The value was truncated");
		}
	} else {
		rc = value_to_fixed(s, &v, c_type, rec, target);
	}
	if (SQL_SUCCEEDED(rc)) {
		SQLLEN zero = 0;

		if (indicator && indicator != octets) {
			memcpy(indicator, &zero, sizeof(zero));
		}
		if (octets) {
			memcpy(octets, &total, sizeof(total));
		}
	}
	return rc;
}

SQLRETURN stmt_fetch(Stmt *s)
{
	SQLUSMALLINT *statuses = s->ird->array_status;
	SQLULEN row, fetched = 0, size = s->ard->array_size;
	SQLRETURN result = SQL_SUCCESS;
	int i, status = 1;

	if (!s->cursor_open) {
		return diag_add(&s->head, "24000", 0, "There is no open cursor");
	}
	piece_clear(s);
	s->on_row = false;
	if (s->ird->rows_processed) {
		*s->ird->rows_processed = 0;
	}
	for (row = 0; row < size; row++) {
		SQLUSMALLINT row_status = SQL_ROW_SUCCESS;

		if (status > 0) {
			status = next_row(s);
		}
		if (status <= 0) {
			if (status < 0) {
				return SQL_ERROR;
			}
			if (statuses) {
				statuses[row] = SQL_ROW_NOROW;
				continue;
			}
			break;
		}
		fetched++;
		for (i = 0; i < s->ard->count && i < s->ird->count && !s->no_data_wanted; i++) {
			SQLRETURN rc;

			if (!s->ard->rec[i].bound) {
				continue;
			}
			rc = fill_column(s, i + 1, &s->ard->rec[i], row);
			if (rc != SQL_SUCCESS) {
				diag_locate(&s->head, (SQLLEN)row + 1, i + 1);
				if (!SQL_SUCCEEDED(rc)) {
					row_status = SQL_ROW_ERROR;
				} else if (row_status == SQL_ROW_SUCCESS) {
					row_status = SQL_ROW_SUCCESS_WITH_INFO;
				}
			}
		}
		if (statuses) {
			statuses[row] = row_status;
		}
		if (row_status != SQL_ROW_SUCCESS) {
			result = row_status == SQL_ROW_ERROR && size == 1 ? SQL_ERROR : SQL_SUCCESS_WITH_INFO;
		}
	}
	if (s->ird->rows_processed) {
		*s->ird->rows_processed = fetched;
	}
	if (!fetched) {
		return SQL_NO_DATA;
	}
	s->on_row = true;
	return result;
}

SQLRETURN stmt_get_data(Stmt *s, SQLUSMALLINT number, SQLSMALLINT c_type, SQLPOINTER data, SQLLEN size, SQLLEN *indicator)
{
	const DescRec *rec = number >= 1 && number <= s->ard->count ? &s->ard->rec[number - 1] : NULL;
	SQLSMALLINT asked = c_type;
	SQLRETURN rc = SQL_SUCCESS;
	SQLLEN total;
	Value v;

	if (!s->cursor_open || !s->on_row) {
		return diag_add(&s->head, "24000", 0, "The cursor is not on a row");
	}
	if (number < 1 || number > s->ird->count) {
		return diag_add(&s->head, "07009", 0, "Invalid column number");
	}
	if (s->ard->array_size > 1) {
		return diag_add(&s->head, "HYC00", 0, "SQLGetData works with single rows only");
	}
	if (size < 0) {
		return diag_add(&s->head, "HY090", 0, "Invalid buffer length");
	}
	if (c_type == SQL_ARD_TYPE) {
		c_type = rec ? rec->concise_type : SQL_C_DEFAULT;
	}
	if (c_type == SQL_C_DEFAULT) {
		c_type = default_c_type(s->ird->rec[number - 1].concise_type);
	}
	if (c_type_size(c_type) < 0) {
		return diag_add(&s->head, "HY003", 0, "Unsupported C type %d", c_type);
	}
	if (!data && (size || !is_stream_c_type(c_type))) {
		return diag_add(&s->head, "HY009", 0, "The buffer is a null pointer");
	}
	if (s->piece.column != number || s->piece.c_type != c_type) {
		piece_clear(s);
	} else if (s->piece.done) {
		return SQL_NO_DATA;
	}
	if (s->piece.column == 0) {
		rc = read_value(s, number, &v);
		if (!SQL_SUCCEEDED(rc)) {
			return rc;
		}
		if (v.kind == V_NULL) {
			rc = put_null(s, indicator);
			if (SQL_SUCCEEDED(rc)) {
				s->piece.column = number;
				s->piece.c_type = c_type;
				s->piece.done = true;
			}
			return rc;
		}
		if (is_stream_c_type(c_type)) {
			rc = value_to_stream(s, &v, c_type, &s->piece.data, &s->piece.length);
			s->piece.length = apply_max_length(s, c_type, s->piece.length);
		} else {
			rc = value_to_fixed(s, &v, c_type, asked == SQL_ARD_TYPE ? rec : NULL, data);
			s->piece.done = SQL_SUCCEEDED(rc);
		}
		if (!SQL_SUCCEEDED(rc)) {
			piece_clear(s);
			return rc;
		}
		s->piece.column = number;
		s->piece.c_type = c_type;
	}
	total = c_type_size(c_type);
	if (is_stream_c_type(c_type)) {
		total = (SQLLEN)(s->piece.length - s->piece.offset);
		s->piece.offset += copy_part(s, c_type, s->piece.data + s->piece.offset, (size_t)total, data, size, &s->piece.done);
		if (!s->piece.done) {
			rc = diag_add(&s->head, "01004", 0, "The value was truncated; call SQLGetData again for the rest");
		}
	}
	if (indicator) {
		memcpy(indicator, &total, sizeof(total));
	}
	return rc;
}
