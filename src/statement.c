/*
 * fourd-odbc - preparing and executing statements.
 *
 * 4D has no prepared statements of its own: preparing is keeping the text, and
 * executing sends it with the parameter values.
 *
 * Copyright (c) 2026 Keisuke Miyako
 * SPDX-License-Identifier: MIT
 */
#include "driver.h"

void stmt_close(Stmt *s)
{
	piece_clear(s);
	if (s->result) {
		wire_free_result(s->dbc, s->result);
		s->result = NULL;
	}
	catalog_free(s->catalog);
	s->catalog = NULL;
	s->cursor_open = s->on_row = false;
	s->position = 0;
}

void stmt_cancel_late(Stmt *s)
{
	int i;

	for (i = 0; i < s->late_count; i++) {
		free(s->late[i].data);
	}
	free(s->late);
	s->late = NULL;
	s->late_count = 0;
	s->late_next = -1;
}

SQLRETURN stmt_prepare(Stmt *s, const char *sql)
{
	const char *state = "42000";
	char error[160] = "", *text;

	if (s->cursor_open) {
		return diag_add(&s->head, "24000", 0, "The statement still has an open cursor");
	}
	stmt_close(s);
	free(s->sql);
	free(s->marks.offsets);
	s->sql = NULL;
	s->marks.offsets = NULL;
	s->marks.count = 0;
	s->prepared = s->described = s->objects_checked = s->lengths_checked = false;
	s->row_count = -1;
	desc_clear(s->ird);
	text = translate_sql(sql, !s->noscan, s->dbc->settings.translate_quotes, &state, error);
	if (!text) {
		return diag_add(&s->head, state, 0, "%s", error);
	}
	s->sql = text;
	s->marks = find_marks(text);
	s->prepared = true;
	return SQL_SUCCESS;
}

/* ------------------------------------------------------------------------ */
/* What the columns are                                                     */
/* ------------------------------------------------------------------------ */

static void describe_type(DescRec *rec, const FourdType *type)
{
	rec->concise_type = type->sql_type;
	split_type(type->sql_type, &rec->type, &rec->datetime_code);
	rec->type_name = type->name;
	rec->length = (SQLULEN)type->column_size;
	rec->precision = (SQLSMALLINT)(type->column_size > INT16_MAX ? 0 : type->column_size);
	rec->octet_length = type->octet_length;
	rec->scale = (SQLSMALLINT)(type->decimal_digits > 0 ? type->decimal_digits : 0);
	rec->searchable = type->searchable;
	rec->nullable = SQL_NULLABLE_UNKNOWN;
	rec->is_unsigned = type->radix < 0;
	switch (type->sql_type) {
		case SQL_BIT: rec->display_size = 1; break;
		case SQL_SMALLINT: rec->display_size = 6; break;
		case SQL_INTEGER: rec->display_size = 11; break;
		case SQL_BIGINT: rec->display_size = 20; break;
		case SQL_DOUBLE: rec->display_size = 24; break;
		case SQL_TYPE_DATE: rec->display_size = 10; break;
		case SQL_TYPE_TIME: rec->display_size = 20; break; /* -1234:00:00.000 */
		case SQL_TYPE_TIMESTAMP: rec->display_size = 23; break;
		case SQL_LONGVARBINARY: rec->display_size = INT32_MAX; break;
		default: rec->display_size = type->column_size;
	}
}

static void describe_result(Stmt *s, FOURD_RESULT *result)
{
	int i, count = result->resultType == RESULT_SET ? fourd_num_columns(result) : 0;

	desc_clear(s->ird);
	for (i = 0; i < count; i++) {
		DescRec *rec = desc_record(s->ird, i + 1);
		FOURD_TYPE type = fourd_get_column_type(result, (unsigned int)i);

		rec->name = xstrdup(fourd_get_column_name(result, (unsigned int)i));
		describe_type(rec, type_of_wire(type));
		rec->length_unknown = type == VK_STRING;
	}
	s->described = true;
	s->lengths_checked = false;
}

/* The reply has no length for Alpha fields; the catalogue does, if we can tell
 * which field a column is. */
void stmt_find_lengths(Stmt *s)
{
	SelectList list;
	bool parsed;
	int i, t;

	if (s->lengths_checked || s->catalog || !s->sql) {
		return;
	}
	s->lengths_checked = true;
	parsed = parse_select(s->sql, &list);
	for (i = 0; i < s->ird->count; i++) {
		DescRec *rec = &s->ird->rec[i];
		const char *column = NULL, *table = NULL;
		int length = 0;

		if (parsed && list.all) {
			column = rec->name;
		} else if (parsed && list.item_count == s->ird->count) {
			column = list.items[i].column;
			table = list.items[i].table;
		}
		for (t = 0; column && t < list.table_count; t++) {
			const char *name = list.tables[t].name;
			int found;

			if (table && ascii_casecmp(table, name) != 0
					&& !(list.tables[t].alias && ascii_casecmp(table, list.tables[t].alias) == 0)) {
				continue;
			}
			found = column_length(s->dbc, name, column);
			if (found < 0) {
				continue; /* not a column of this table */
			}
			length = found;
			free(rec->base_table);
			free(rec->base_column);
			rec->base_table = xstrdup(name);
			rec->base_column = xstrdup(column);
			break;
		}
		if (rec->length_unknown) {
			if (!length) {
				length = (int)s->dbc->settings.max_varchar;
			}
			rec->length = (SQLULEN)length;
			rec->precision = (SQLSMALLINT)length;
			rec->display_size = length;
			rec->octet_length = (SQLLEN)length * 2;
			rec->length_unknown = false;
		}
	}
	if (parsed) {
		free_select(&list);
	}
}

void stmt_set_catalog(Stmt *s, Catalog *catalog)
{
	int i;

	stmt_close(s);
	desc_clear(s->ird);
	for (i = 0; i < catalog->column_count; i++) {
		DescRec *rec = desc_record(s->ird, i + 1);
		const CatColumn *column = &catalog->columns[i];

		rec->name = xstrdup(column->name);
		rec->nullable = SQL_NULLABLE;
		rec->concise_type = rec->type = column->type;
		rec->searchable = SQL_PRED_NONE;
		if (column->type == SQL_WVARCHAR) {
			rec->type_name = "VARCHAR";
			rec->length = (SQLULEN)column->size;
			rec->display_size = column->size;
			rec->octet_length = (SQLLEN)column->size * 2;
		} else {
			rec->type_name = column->type == SQL_SMALLINT ? "SMALLINT" : "INT";
			rec->length = column->type == SQL_SMALLINT ? 5 : 10;
			rec->display_size = column->type == SQL_SMALLINT ? 6 : 11;
			rec->octet_length = column->type == SQL_SMALLINT ? 2 : 4;
		}
		rec->precision = (SQLSMALLINT)rec->length;
	}
	free(s->sql);
	s->sql = NULL;
	free(s->marks.offsets);
	s->marks.offsets = NULL;
	s->marks.count = 0;
	s->prepared = false;
	s->catalog = catalog;
	s->described = s->lengths_checked = s->cursor_open = true;
	s->row_count = (SQLLEN)catalog->row_count;
}

/* ------------------------------------------------------------------------ */
/* Sending                                                                  */
/* ------------------------------------------------------------------------ */

/* 4D takes no NULL as a parameter, but it does in the text. */
static char *text_with_nulls(const char *sql, const Marks *marks, const Param *params, bool *any)
{
	Str out = {0};
	size_t at = 0;
	int i;

	for (i = 0; i < marks->count; i++) {
		if (params[i].kind == P_NULL) {
			str_add(&out, sql + at, marks->offsets[i] - at);
			str_puts(&out, "NULL");
			at = marks->offsets[i] + 1;
			*any = true;
		}
	}
	str_puts(&out, sql + at);
	return out.data;
}

static FOURD_RESULT *execute_and_count(Dbc *dbc, Head *errors, const char *sql, const Param *params, int count)
{
	FOURD_RESULT *result = wire_execute(dbc, errors, sql, params, count);

	dbc->affected = result ? (SQLLEN)fourd_affected_rows(dbc->server) : -1;
	return result;
}

/* START, COMMIT and ROLLBACK in the application's own SQL. */
static FOURD_RESULT *control_transaction(Dbc *dbc, Head *errors, const char *sql)
{
	bool commit = first_word_is(sql, "COMMIT"), start = first_word_is(sql, "START");
	FOURD_RESULT *result;

	if (dbc->transaction_failed && (start || commit)) {
		diag_add(errors, "25S03", 0, "A statement failed, and the whole transaction was rolled back");
		if (commit && dbc->depth == 1) { /* as with SQLEndTran, this ends it */
			dbc->transaction_failed = false;
			dbc->depth = 0;
		}
		return NULL;
	}
	result = execute_and_count(dbc, errors, sql, NULL, 0);
	if (!result) {
		if (dbc->depth && !dbc->transaction_failed && dbc->was_sent && wire_is_connected(dbc)) {
			abandon_transaction(dbc, errors);
		}
	} else if (start) {
		dbc->depth++;
	} else if (dbc->depth && !--dbc->depth) {
		dbc->transaction_failed = false;
		if (!settle_transactions(dbc, errors, commit)) {
			wire_free_result(dbc, result);
			return NULL;
		}
	}
	/* What an inner one has changed is for the outer one to lose. */
	return result;
}

/* Outside of a transaction 4D keeps the rows that a statement had changed
 * before it failed. One around the statement makes it all or nothing. */
static FOURD_RESULT *execute_as_a_whole(Dbc *dbc, Head *errors, const char *sql, const Param *params, int count)
{
	FOURD_RESULT *result;
	int code;

	if (!wire_control(dbc, errors, "START TRANSACTION")) {
		return NULL;
	}
	result = execute_and_count(dbc, errors, sql, params, count);
	if (result && wire_control(dbc, errors, "COMMIT TRANSACTION")) {
		return result;
	}
	code = wire_last_error(dbc);
	wire_free_result(dbc, result);
	if (wire_is_connected(dbc) && !wire_control(dbc, errors, "ROLLBACK TRANSACTION")) {
		wire_drop(dbc);
	}
	dbc->server->error_code = code; /* the one that counts */
	return NULL;
}

/* In manual commit mode the first statement starts a transaction; the
 * application can also start one in SQL, in either mode. A failing statement can
 * end the innermost one without a word, so that a transaction around each
 * statement keeps the others safe, as programs expect. It costs two short
 * requests, which are saved as long as there is nothing to lose.
 *
 * Not every error ends it: one in the syntax or in a row does not, and the
 * number does not tell. There is no way to ask, and a guess loses data: a COMMIT
 * would end the inner transaction and leave the outer one open. So the doubtful
 * ones are counted, and settle_transactions() ends them with the last.
 *
 * Where the application nests transactions itself, one COMMIT too many would end
 * its outer one. So an error there undoes them all: see abandon_transaction(). */
static FOURD_RESULT *execute_in_transaction(Stmt *s, Head *errors, const char *sql, const Param *params, int count)
{
	Dbc *dbc = s->dbc;
	FOURD_RESULT *result;
	bool nested;

	if (first_word_is(sql, "START") || first_word_is(sql, "COMMIT") || first_word_is(sql, "ROLLBACK")) {
		return control_transaction(dbc, errors, sql);
	}
	if (dbc->transaction_failed) {
		diag_add(errors, "25S03", 0,
			"A statement failed, and the whole transaction was rolled back; end it with SQLEndTran or a ROLLBACK for each START");
		return NULL;
	}
	if (!dbc->depth && dbc->autocommit) {
		return changes_many_rows(sql) ? execute_as_a_whole(dbc, errors, sql, params, count)
			: execute_and_count(dbc, errors, sql, params, count);
	}
	nested = dbc->depth == 1 && dbc->has_changes && dbc->settings.statement_rollback;
	if (!dbc->depth || nested) {
		if (!wire_control(dbc, errors, "START TRANSACTION")) {
			return NULL;
		}
		dbc->depth = 1;
	}
	result = execute_and_count(dbc, errors, sql, params, count);
	if (result) {
		if (nested && !wire_control(dbc, errors, "COMMIT TRANSACTION")) {
			if (wire_is_connected(dbc)) {
				dbc->unsettled++;
			}
			wire_free_result(dbc, result);
			return NULL;
		}
		if (!first_word_is(sql, "SELECT") || contains_word(sql, "FOR")) {
			dbc->has_changes = true;
		}
	} else if (!wire_is_connected(dbc)) {
		/* 4D has rolled everything back. */
	} else if (nested) {
		dbc->unsettled++;
	} else if (dbc->was_sent) {
		abandon_transaction(dbc, errors);
	}
	return result;
}

static FOURD_RESULT *send_statement(Stmt *s, const char *sql, Param *params, int count)
{
	bool any_null = false, changed = false;
	Marks marks = find_marks(sql);
	Head errors = {0};
	FOURD_RESULT *result;
	char *text;
	int i, code;

	text = text_with_nulls(sql, &marks, params, &any_null);
	free(marks.offsets);
	errors.type = SQL_HANDLE_STMT;
	result = execute_in_transaction(s, &errors, text, params, count);
	if (!result) {
		code = wire_last_error(s->dbc);
		/* 4D does not convert between text and numbers. A program that sends
		 * every value as text gets a second chance. */
		if ((code == 1108 || code == 1111 || code == 1124) && !s->dbc->transaction_failed) {
			for (i = 0; i < count; i++) {
				Param number;

				if (param_as_number(&params[i], &number)) {
					param_free(&params[i]);
					params[i] = number;
					changed = true;
				}
			}
			if (changed) {
				diag_clear(&errors);
				result = execute_in_transaction(s, &errors, text, params, count);
			}
		} else if (code == 1301 && any_null) {
			diag_add(&errors, "42000", 0,
				"A NULL parameter is written into the statement as NULL; 4D allows that in VALUES and SET, but not in \"= ?\": use IS NULL");
		}
	}
	diag_move(&errors, &s->head);
	free(text);
	return result;
}

/* 4D has its own binary format for objects, but it casts them to JSON. */
static SQLRETURN ask_for_json(Stmt *s, Param *params, int count)
{
	SelectList list;
	FOURD_RESULT *result;
	char *probe = NULL;
	Str out = {0};
	bool found = false;
	int i, columns;

	s->objects_checked = true;
	if (!parse_select(s->sql, &list)) {
		return SQL_SUCCESS;
	}
	for (i = 0; !list.all && i < list.item_count; i++) {
		if (!list.items[i].column) {
			break;
		}
	}
	if (((list.all && list.table_count == 1) || (!list.all && i == list.item_count))) {
		probe = limit_rows(s->sql, 0);
	}
	if (!probe) {
		free_select(&list);
		return SQL_SUCCESS;
	}
	result = send_statement(s, probe, params, count);
	free(probe);
	if (!result) {
		free_select(&list);
		return SQL_ERROR;
	}
	columns = fourd_num_columns(result);
	str_add(&out, s->sql, list.list_start);
	for (i = 0; i < columns; i++) {
		const char *name = fourd_get_column_name(result, (unsigned int)i);
		bool object = fourd_get_column_type(result, (unsigned int)i) == VK_BLOB_OBJ;
		const SelectItem *item = list.all ? NULL : i < list.item_count ? &list.items[i] : NULL;

		found = found || object;
		str_puts(&out, i ? ", " : "");
		str_puts(&out, object ? "CAST(" : "");
		if (!item) {
			str_puts(&out, "[");
			str_puts(&out, name);
			str_puts(&out, "]");
		} else if (object) {
			if (item->table) {
				str_puts(&out, "[");
				str_puts(&out, item->table);
				str_puts(&out, "].");
			}
			str_puts(&out, "[");
			str_puts(&out, item->column);
			str_puts(&out, "]");
		} else {
			str_add(&out, s->sql + item->start, item->end - item->start);
		}
		if (object || !item) {
			str_puts(&out, object ? " AS CLOB) AS [" : " AS [");
			str_puts(&out, name);
			str_puts(&out, "]");
		}
	}
	str_puts(&out, s->sql + list.list_end);
	free_select(&list);
	wire_free_result(s->dbc, result);
	if (found) {
		free(s->sql);
		free(s->marks.offsets);
		s->sql = out.data;
		s->marks = find_marks(s->sql);
	} else {
		free(out.data);
	}
	return SQL_SUCCESS;
}

/* Between SQLPrepare and SQLExecute: the statement is run for no rows. */
SQLRETURN stmt_describe(Stmt *s)
{
	FOURD_RESULT *result;
	char *probe = NULL;

	if (s->described) {
		return SQL_SUCCESS;
	}
	if (!s->sql) {
		return diag_add(&s->head, "HY010", 0, "No statement has been prepared");
	}
	if (!has_result_set(s->sql)) {
		desc_clear(s->ird);
		s->described = true;
		return SQL_SUCCESS;
	}
	if (is_select(s->sql) && s->marks.count == 0) {
		if (s->dbc->settings.objects_as_json && !s->objects_checked && !SQL_SUCCEEDED(ask_for_json(s, NULL, 0))) {
			return SQL_ERROR;
		}
		probe = limit_rows(s->sql, 0);
	}
	if (!probe) {
		return diag_add(&s->head, "HY010", 0,
			"4D describes the columns of a statement with parameters only when it is executed");
	}
	result = send_statement(s, probe, NULL, 0);
	free(probe);
	if (!result) {
		return SQL_ERROR;
	}
	describe_result(s, result);
	wire_free_result(s->dbc, result);
	return SQL_SUCCESS;
}

/* ------------------------------------------------------------------------ */
/* Parameters                                                               */
/* ------------------------------------------------------------------------ */

static void locate_param(const Desc *apd, const DescRec *rec, const DescRec *sql, SQLULEN row, const char **data, SQLLEN *length)
{
	SQLLEN offset = apd->bind_offset ? *apd->bind_offset : 0;
	SQLSMALLINT c_type = rec->concise_type == SQL_C_DEFAULT ? default_c_type(sql->concise_type) : rec->concise_type;
	SQLLEN size = c_type_size(c_type) ? c_type_size(c_type) : rec->octet_length;
	SQLLEN data_step = apd->bind_type ? apd->bind_type : size;
	SQLLEN length_step = apd->bind_type ? apd->bind_type : (SQLLEN)sizeof(SQLLEN);

	*data = rec->data ? (const char *)rec->data + offset + (SQLLEN)row * data_step : NULL;
	*length = c_type == SQL_C_BINARY ? rec->octet_length : SQL_NTS;
	if (rec->indicator_ptr) {
		SQLLEN indicator;

		memcpy(&indicator, (const char *)rec->indicator_ptr + offset + (SQLLEN)row * length_step, sizeof(indicator));
		if (indicator == SQL_NULL_DATA) {
			*length = indicator;
			return;
		}
	}
	if (rec->octet_length_ptr) {
		memcpy(length, (const char *)rec->octet_length_ptr + offset + (SQLLEN)row * length_step, sizeof(*length));
	}
}

static bool is_late(SQLLEN length)
{
	return length == SQL_DATA_AT_EXEC || length <= SQL_LEN_DATA_AT_EXEC_OFFSET;
}

static SQLULEN set_count(const Stmt *s)
{
	return s->marks.count ? s->apd->array_size : 1;
}

static bool set_is_ignored(const Stmt *s, SQLULEN row)
{
	return s->marks.count && s->apd->array_status && s->apd->array_status[row] == SQL_PARAM_IGNORE;
}

static SQLRETURN check_params(Stmt *s)
{
	int i;

	for (i = 0; i < s->marks.count; i++) {
		if (i >= s->apd->count || i >= s->ipd->count || !s->apd->rec[i].bound) {
			return diag_add(&s->head, "07002", 0, "Parameter %d of %d is not bound", i + 1, s->marks.count);
		}
	}
	return SQL_SUCCESS;
}

static SQLRETURN collect_params(Stmt *s, SQLULEN row, Param *params)
{
	SQLRETURN result = SQL_SUCCESS;
	int i, j;

	for (i = 0; i < s->marks.count; i++) {
		const DescRec *c = &s->apd->rec[i], *sql = &s->ipd->rec[i];
		const char *data;
		SQLLEN length;
		SQLRETURN rc;

		locate_param(s->apd, c, sql, row, &data, &length);
		if (is_late(length)) {
			for (j = 0; j < s->late_count && !(s->late[j].parameter == i && s->late[j].row == row); j++) {
			}
			if (j == s->late_count) {
				return diag_add(&s->head, "HY010", 0, "The value of parameter %d was not sent", i + 1);
			}
			data = s->late[j].data;
			length = s->late[j].is_null ? SQL_NULL_DATA : (SQLLEN)s->late[j].length;
		}
		rc = param_from_c(s, c, sql, data, length, &params[i]);
		if (rc != SQL_SUCCESS) {
			diag_locate(&s->head, (SQLLEN)row + 1, i + 1);
			result = rc;
		}
		if (!SQL_SUCCEEDED(rc)) {
			return rc;
		}
	}
	return result;
}

/* ------------------------------------------------------------------------ */
/* Executing                                                                */
/* ------------------------------------------------------------------------ */

static SQLRETURN run_set(Stmt *s, SQLULEN row)
{
	Param *params = xcalloc((size_t)s->marks.count + 1, sizeof(*params));
	FOURD_RESULT *result = NULL;
	int i, count = s->marks.count;
	SQLRETURN rc = collect_params(s, row, params);

	if (SQL_SUCCEEDED(rc) && s->dbc->settings.objects_as_json && !s->objects_checked && is_select(s->sql)
			&& !SQL_SUCCEEDED(ask_for_json(s, params, count))) {
		rc = SQL_ERROR;
	}
	if (SQL_SUCCEEDED(rc)) {
		result = send_statement(s, s->sql, params, count);
		if (!result) {
			rc = SQL_ERROR;
		}
	}
	for (i = 0; i < count; i++) {
		param_free(&params[i]);
	}
	free(params);
	if (!result) {
		return rc;
	}
	if (!s->described || result->resultType == RESULT_SET) {
		describe_result(s, result);
	}
	if (result->resultType == RESULT_SET) {
		s->result = result;
		s->cursor_open = true;
		s->row_count = (SQLLEN)fourd_num_rows(result);
	} else {
		/* For CREATE TABLE and the like 4D has a number too, of no meaning. */
		if (s->dbc->affected >= 0 && (first_word_is(s->sql, "INSERT") || first_word_is(s->sql, "UPDATE")
				|| first_word_is(s->sql, "DELETE"))) {
			s->row_count = (s->row_count < 0 ? 0 : s->row_count) + s->dbc->affected;
			/* Seen once with 4D 21.2, and the row was not there. */
			if (s->dbc->affected == 0 && first_word_is(s->sql, "INSERT") && contains_word(s->sql, "VALUES")) {
				rc = diag_add(&s->head, "HY000", 0, "[4D] The row was not inserted; 4D gives no reason");
			}
		}
		wire_free_result(s->dbc, result);
	}
	return rc;
}

static SQLRETURN run(Stmt *s)
{
	SQLULEN row, sets = set_count(s), failed = 0, tried = 0;
	SQLRETURN result = SQL_SUCCESS, rc;
	SQLUSMALLINT *status = s->ipd->array_status;

	s->row_count = -1;
	for (row = 0; row < sets; row++) {
		if (s->marks.count && s->ipd->rows_processed) {
			*s->ipd->rows_processed = row + 1;
		}
		if (set_is_ignored(s, row)) {
			if (status) {
				status[row] = SQL_PARAM_UNUSED;
			}
			continue;
		}
		tried++;
		rc = run_set(s, row);
		if (s->marks.count && status) {
			status[row] = rc == SQL_SUCCESS ? SQL_PARAM_SUCCESS : SQL_SUCCEEDED(rc) ? SQL_PARAM_SUCCESS_WITH_INFO : SQL_PARAM_ERROR;
		}
		if (rc != SQL_SUCCESS) {
			if (sets > 1) {
				diag_locate(&s->head, (SQLLEN)row + 1, 0);
			}
			failed += !SQL_SUCCEEDED(rc);
			result = SQL_SUCCESS_WITH_INFO;
		}
		if (!SQL_SUCCEEDED(rc) && s->dbc->transaction_failed) { /* the sets before it are undone, too */
			SQLULEN other;

			for (other = 0; s->marks.count && status && other < sets; other++) {
				if (status[other] != SQL_PARAM_UNUSED || other > row) {
					status[other] = other > row ? SQL_PARAM_UNUSED : SQL_PARAM_ERROR;
				}
			}
			s->row_count = -1;
			return SQL_ERROR;
		}
		if (!SQL_SUCCEEDED(rc) && !wire_is_connected(s->dbc)) {
			for (row++; s->marks.count && status && row < sets; row++) {
				status[row] = SQL_PARAM_UNUSED;
			}
			return SQL_ERROR;
		}
	}
	if (tried && failed == tried) {
		return SQL_ERROR;
	}
	if (first_word_is(s->sql, "CREATE") || first_word_is(s->sql, "ALTER") || first_word_is(s->sql, "DROP")) {
		columns_free(s->dbc->columns); /* read again when needed */
		s->dbc->columns = NULL;
	}
	if (result == SQL_SUCCESS && s->row_count == 0 && s->dbc->env->odbc_version != SQL_OV_ODBC2
			&& (first_word_is(s->sql, "UPDATE") || first_word_is(s->sql, "DELETE"))) {
		return SQL_NO_DATA; /* says the standard, for a searched UPDATE or DELETE */
	}
	return result;
}

SQLRETURN stmt_execute(Stmt *s)
{
	SQLULEN row, sets;
	int i;

	if (!s->sql) {
		return diag_add(&s->head, "HY010", 0, "No statement has been prepared");
	}
	if (s->cursor_open) {
		return diag_add(&s->head, "24000", 0, "The statement still has an open cursor");
	}
	if (!SQL_SUCCEEDED(check_params(s))) {
		return SQL_ERROR;
	}
	sets = set_count(s);
	if (sets > 1 && has_result_set(s->sql)) {
		return diag_add(&s->head, "HYC00", 0, "A query cannot be run with an array of parameters");
	}
	stmt_cancel_late(s);
	for (row = 0; s->marks.count && row < sets; row++) {
		for (i = 0; !set_is_ignored(s, row) && i < s->marks.count; i++) {
			const char *data;
			SQLLEN length;

			locate_param(s->apd, &s->apd->rec[i], &s->ipd->rec[i], row, &data, &length);
			if (is_late(length)) {
				s->late = xrealloc(s->late, (size_t)(s->late_count + 1) * sizeof(LateParam));
				memset(&s->late[s->late_count], 0, sizeof(LateParam));
				s->late[s->late_count].parameter = i;
				s->late[s->late_count++].row = row;
			}
		}
	}
	return s->late_count ? SQL_NEED_DATA : run(s);
}

SQLRETURN stmt_param_data(Stmt *s, SQLPOINTER *token)
{
	SQLRETURN rc;

	if (!s->late_count) {
		return diag_add(&s->head, "HY010", 0, "No parameter is waiting for data");
	}
	if (s->late_next >= 0 && !s->late[s->late_next].given) {
		return diag_add(&s->head, "HY010", 0, "SQLPutData was not called for parameter %d", s->late[s->late_next].parameter + 1);
	}
	if (++s->late_next < s->late_count) {
		const LateParam *late = &s->late[s->late_next];
		const char *data;
		SQLLEN length;

		if (late->parameter >= s->apd->count || late->parameter >= s->ipd->count) {
			stmt_cancel_late(s);
			return diag_add(&s->head, "07002", 0, "The parameters were unbound");
		}
		locate_param(s->apd, &s->apd->rec[late->parameter], &s->ipd->rec[late->parameter], late->row, &data, &length);
		if (token) {
			*token = (SQLPOINTER)data;
		}
		return SQL_NEED_DATA;
	}
	rc = SQL_SUCCEEDED(check_params(s)) ? run(s) : SQL_ERROR;
	stmt_cancel_late(s);
	return rc;
}

SQLRETURN stmt_put_data(Stmt *s, SQLPOINTER data, SQLLEN length)
{
	LateParam *late;
	const DescRec *c, *sql;
	SQLSMALLINT c_type;
	SQLLEN size;

	if (!s->late_count || s->late_next < 0 || s->late_next >= s->late_count) {
		return diag_add(&s->head, "HY010", 0, "No parameter is waiting for data");
	}
	late = &s->late[s->late_next];
	if (late->parameter >= s->apd->count || late->parameter >= s->ipd->count) {
		return diag_add(&s->head, "07002", 0, "The parameters were unbound");
	}
	c = &s->apd->rec[late->parameter];
	sql = &s->ipd->rec[late->parameter];
	c_type = c->concise_type == SQL_C_DEFAULT ? default_c_type(sql->concise_type) : c->concise_type;
	size = c_type_size(c_type);
	if (late->given && (late->is_null || length == SQL_NULL_DATA)) {
		return diag_add(&s->head, "HY020", 0, "NULL cannot be combined with other data");
	}
	if (length == SQL_NULL_DATA) {
		late->is_null = late->given = true;
		return SQL_SUCCESS;
	}
	if (size > 0) {
		if (late->given) {
			return diag_add(&s->head, "HY019", 0, "Only text and binary data can be sent in pieces");
		}
		length = size;
	} else if (length == SQL_NTS && c_type != SQL_C_BINARY) {
		length = !data ? 0 : c_type == SQL_C_WCHAR ? (SQLLEN)units_length(data, s->dbc->width) * s->dbc->width : (SQLLEN)strlen(data);
	}
	if (length < 0) {
		return diag_add(&s->head, "HY090", 0, "Invalid length");
	}
	if (!data && length) {
		return diag_add(&s->head, "HY009", 0, "The data is a null pointer");
	}
	if (late->length + (size_t)length > INT32_MAX) {
		return diag_add(&s->head, "HY001", 0, "The value is too large for 4D");
	}
	if (length) {
		char *grown = realloc(late->data, late->length + (size_t)length);

		if (!grown) {
			return diag_add(&s->head, "HY001", 0, "Out of memory");
		}
		late->data = grown;
		memcpy(late->data + late->length, data, (size_t)length);
		late->length += (size_t)length;
	}
	late->given = true;
	return SQL_SUCCESS;
}

SQLRETURN stmt_bind_parameter(Stmt *s, SQLUSMALLINT number, SQLSMALLINT io, SQLSMALLINT c_type, SQLSMALLINT sql_type,
	SQLULEN size, SQLSMALLINT digits, SQLPOINTER data, SQLLEN buffer_length, SQLLEN *indicator)
{
	DescRec *c, *sql;

	if (number < 1 || number > INT16_MAX) {
		return diag_add(&s->head, "07009", 0, "Invalid parameter number");
	}
	if (io == SQL_PARAM_OUTPUT || io == SQL_PARAM_INPUT_OUTPUT) {
		return diag_add(&s->head, "HYC00", 0, "4D has input parameters only");
	}
	if (io != SQL_PARAM_INPUT) {
		return diag_add(&s->head, "HY105", 0, "Invalid parameter type");
	}
	if (c_type_size(c_type) < 0) {
		return diag_add(&s->head, c_type >= SQL_C_INTERVAL_YEAR && c_type <= SQL_C_INTERVAL_MINUTE_TO_SECOND ? "HYC00" : "HY003", 0,
			"Unsupported C type %d", c_type);
	}
	if (buffer_length < 0) {
		return diag_add(&s->head, "HY090", 0, "Invalid buffer length");
	}
	if (!data && !indicator) {
		return diag_add(&s->head, "HY009", 0, "Neither a value nor an indicator is given");
	}
	c = desc_record(s->apd, number);
	sql = desc_record(s->ipd, number);
	c->concise_type = c_type;
	split_type(c_type, &c->type, &c->datetime_code);
	c->octet_length = buffer_length;
	c->data = data;
	c->octet_length_ptr = c->indicator_ptr = indicator;
	c->precision = 38;
	c->scale = digits;
	c->bound = true;
	sql->concise_type = sql_type;
	split_type(sql_type, &sql->type, &sql->datetime_code);
	sql->length = size;
	sql->precision = (SQLSMALLINT)(size > INT16_MAX ? 0 : size);
	sql->scale = digits;
	sql->parameter_type = io;
	return SQL_SUCCESS;
}

/* ------------------------------------------------------------------------ */
/* Attributes                                                               */
/* ------------------------------------------------------------------------ */

SQLRETURN stmt_get_attribute(Stmt *s, SQLINTEGER attribute, SQLPOINTER value, SQLINTEGER *length)
{
	SQLPOINTER pointer = NULL;
	SQLULEN number = 0;
	bool is_pointer = false;

#define POINTER(p) pointer = (SQLPOINTER)(p); is_pointer = true; break
	switch (attribute) {
		case SQL_ATTR_APP_ROW_DESC: POINTER(s->ard);
		case SQL_ATTR_APP_PARAM_DESC: POINTER(s->apd);
		case SQL_ATTR_IMP_ROW_DESC: POINTER(s->ird);
		case SQL_ATTR_IMP_PARAM_DESC: POINTER(s->ipd);
		case SQL_ATTR_PARAM_BIND_OFFSET_PTR: POINTER(s->apd->bind_offset);
		case SQL_ATTR_PARAM_OPERATION_PTR: POINTER(s->apd->array_status);
		case SQL_ATTR_PARAM_STATUS_PTR: POINTER(s->ipd->array_status);
		case SQL_ATTR_PARAMS_PROCESSED_PTR: POINTER(s->ipd->rows_processed);
		case SQL_ATTR_ROW_BIND_OFFSET_PTR: POINTER(s->ard->bind_offset);
		case SQL_ATTR_ROW_OPERATION_PTR: POINTER(s->ard->array_status);
		case SQL_ATTR_ROW_STATUS_PTR: POINTER(s->ird->array_status);
		case SQL_ATTR_ROWS_FETCHED_PTR: POINTER(s->ird->rows_processed);
		case SQL_ATTR_FETCH_BOOKMARK_PTR: POINTER(NULL);
		case SQL_ATTR_PARAM_BIND_TYPE: number = (SQLULEN)s->apd->bind_type; break;
		case SQL_ATTR_PARAMSET_SIZE: number = s->apd->array_size; break;
		case SQL_ATTR_ROW_BIND_TYPE: number = (SQLULEN)s->ard->bind_type; break;
		case SQL_ATTR_ROW_ARRAY_SIZE:
		case SQL_ROWSET_SIZE: number = s->ard->array_size; break;
		case SQL_ATTR_CURSOR_TYPE: number = SQL_CURSOR_FORWARD_ONLY; break;
		case SQL_ATTR_CONCURRENCY: number = SQL_CONCUR_READ_ONLY; break;
		case SQL_ATTR_CURSOR_SCROLLABLE: number = SQL_NONSCROLLABLE; break;
		case SQL_ATTR_CURSOR_SENSITIVITY: number = SQL_UNSPECIFIED; break;
		case SQL_ATTR_MAX_ROWS: number = s->max_rows; break;
		case SQL_ATTR_MAX_LENGTH: number = s->max_length; break;
		case SQL_ATTR_NOSCAN: number = s->noscan ? SQL_NOSCAN_ON : SQL_NOSCAN_OFF; break;
		case SQL_ATTR_METADATA_ID: number = s->metadata_id; break;
		case SQL_ATTR_RETRIEVE_DATA: number = s->no_data_wanted ? SQL_RD_OFF : SQL_RD_ON; break;
		case SQL_ATTR_ROW_NUMBER: number = s->on_row ? s->position : 0; break;
		case SQL_ATTR_ASYNC_ENABLE: number = SQL_ASYNC_ENABLE_OFF; break;
		case SQL_ATTR_ENABLE_AUTO_IPD: number = SQL_FALSE; break;
		case SQL_ATTR_KEYSET_SIZE:
		case SQL_ATTR_QUERY_TIMEOUT: number = 0; break;
		case SQL_ATTR_USE_BOOKMARKS: number = SQL_UB_OFF; break;
		case SQL_ATTR_SIMULATE_CURSOR: number = SQL_SC_NON_UNIQUE; break;
		default:
			return diag_add(&s->head, "HYC00", 0, "Statement attribute %d is not supported", (int)attribute);
	}
#undef POINTER
	if (value) {
		if (is_pointer) {
			memcpy(value, &pointer, sizeof(pointer));
		} else {
			memcpy(value, &number, sizeof(number));
		}
	}
	if (length) {
		*length = is_pointer ? SQL_IS_POINTER : (SQLINTEGER)sizeof(number);
	}
	return SQL_SUCCESS;
}

static SQLRETURN if_wanted(Stmt *s, bool as_wanted, const char *text)
{
	return as_wanted ? SQL_SUCCESS : diag_add(&s->head, "01S02", 0, "%s", text);
}

static SQLRETURN set_descriptor(Stmt *s, Desc **slot, Desc *own, SQLPOINTER value)
{
	Desc *desc = value;

	if (!desc) {
		*slot = own;
		return SQL_SUCCESS;
	}
	if (desc != own && !handle_check(desc, SQL_HANDLE_DESC)) {
		return diag_add(&s->head, "HY024", 0, "Not a descriptor");
	}
	if (desc != own && (!desc->explicitly_allocated || desc->dbc != s->dbc)) {
		return diag_add(&s->head, desc->dbc == s->dbc ? "HY017" : "HY024", 0,
			"The descriptor belongs to another statement or connection");
	}
	*slot = desc;
	return SQL_SUCCESS;
}

SQLRETURN stmt_set_attribute(Stmt *s, SQLINTEGER attribute, SQLPOINTER value)
{
	SQLULEN number = (SQLULEN)(uintptr_t)value;

	switch (attribute) {
		case SQL_ATTR_APP_ROW_DESC: return set_descriptor(s, &s->ard, &s->own_ard, value);
		case SQL_ATTR_APP_PARAM_DESC: return set_descriptor(s, &s->apd, &s->own_apd, value);
		case SQL_ATTR_IMP_ROW_DESC:
		case SQL_ATTR_IMP_PARAM_DESC:
			return diag_add(&s->head, "HY017", 0, "Implementation descriptors cannot be replaced");
		case SQL_ATTR_PARAM_BIND_OFFSET_PTR: s->apd->bind_offset = value; return SQL_SUCCESS;
		case SQL_ATTR_PARAM_OPERATION_PTR: s->apd->array_status = value; return SQL_SUCCESS;
		case SQL_ATTR_PARAM_STATUS_PTR: s->ipd->array_status = value; return SQL_SUCCESS;
		case SQL_ATTR_PARAMS_PROCESSED_PTR: s->ipd->rows_processed = value; return SQL_SUCCESS;
		case SQL_ATTR_ROW_BIND_OFFSET_PTR: s->ard->bind_offset = value; return SQL_SUCCESS;
		case SQL_ATTR_ROW_OPERATION_PTR: s->ard->array_status = value; return SQL_SUCCESS;
		case SQL_ATTR_ROW_STATUS_PTR: s->ird->array_status = value; return SQL_SUCCESS;
		case SQL_ATTR_ROWS_FETCHED_PTR: s->ird->rows_processed = value; return SQL_SUCCESS;
		case SQL_ATTR_PARAM_BIND_TYPE: s->apd->bind_type = (SQLINTEGER)number; return SQL_SUCCESS;
		case SQL_ATTR_ROW_BIND_TYPE: s->ard->bind_type = (SQLINTEGER)number; return SQL_SUCCESS;
		case SQL_ATTR_PARAMSET_SIZE:
		case SQL_ATTR_ROW_ARRAY_SIZE:
		case SQL_ROWSET_SIZE:
			if (number < 1) {
				return diag_add(&s->head, "HY024", 0, "The array size must be at least 1");
			}
			*(attribute == SQL_ATTR_PARAMSET_SIZE ? &s->apd->array_size : &s->ard->array_size) = number;
			return SQL_SUCCESS;
		case SQL_ATTR_CURSOR_TYPE:
			return if_wanted(s, number == SQL_CURSOR_FORWARD_ONLY, "Cursors move forward only");
		case SQL_ATTR_CONCURRENCY:
			return if_wanted(s, number == SQL_CONCUR_READ_ONLY, "Cursors are read-only");
		case SQL_ATTR_CURSOR_SCROLLABLE:
			return number == SQL_NONSCROLLABLE ? SQL_SUCCESS : diag_add(&s->head, "HYC00", 0, "Cursors move forward only");
		case SQL_ATTR_CURSOR_SENSITIVITY:
			return number == SQL_UNSPECIFIED ? SQL_SUCCESS
				: diag_add(&s->head, "HYC00", 0, "The sensitivity of a cursor cannot be chosen");
		case SQL_ATTR_MAX_ROWS: s->max_rows = number; return SQL_SUCCESS;
		case SQL_ATTR_MAX_LENGTH: s->max_length = number; return SQL_SUCCESS;
		case SQL_ATTR_NOSCAN: s->noscan = number == SQL_NOSCAN_ON; return SQL_SUCCESS;
		case SQL_ATTR_METADATA_ID: s->metadata_id = number != 0; return SQL_SUCCESS;
		case SQL_ATTR_RETRIEVE_DATA: s->no_data_wanted = number == SQL_RD_OFF; return SQL_SUCCESS;
		case SQL_ATTR_QUERY_TIMEOUT:
			return if_wanted(s, number == 0, "4D has no time limit for a query; ReadTimeout limits the wait for the server");
		case SQL_ATTR_KEYSET_SIZE: return if_wanted(s, number == 0, "There are no keyset cursors");
		case SQL_ATTR_SIMULATE_CURSOR: return if_wanted(s, number == SQL_SC_NON_UNIQUE, "There are no positioned updates");
		case SQL_ATTR_ASYNC_ENABLE:
			return number == SQL_ASYNC_ENABLE_OFF ? SQL_SUCCESS
				: diag_add(&s->head, "HYC00", 0, "Asynchronous calls are not supported");
		case SQL_ATTR_USE_BOOKMARKS:
			return number == SQL_UB_OFF ? SQL_SUCCESS : diag_add(&s->head, "HYC00", 0, "There are no bookmarks");
		case SQL_ATTR_ENABLE_AUTO_IPD:
			return number == SQL_FALSE ? SQL_SUCCESS : diag_add(&s->head, "HYC00", 0, "4D cannot describe parameters");
		default:
			return diag_add(&s->head, "HYC00", 0, "Statement attribute %d is not supported", (int)attribute);
	}
}

SQLRETURN stmt_column_attribute(Stmt *s, SQLUSMALLINT column, SQLUSMALLINT field, SQLPOINTER text, SQLSMALLINT size,
	SQLSMALLINT *length, SQLLEN *number)
{
	SQLRETURN rc = stmt_describe(s);
	SQLINTEGER n = 0;
	union { SQLSMALLINT s; SQLINTEGER i; SQLLEN l; } out = {0};

	if (!SQL_SUCCEEDED(rc)) {
		return rc;
	}
	if (field == SQL_DESC_COUNT || field == SQL_COLUMN_COUNT) {
		if (number) {
			*number = s->ird->count;
		}
		return SQL_SUCCESS;
	}
	if (s->ird->count == 0) {
		return diag_add(&s->head, "07005", 0, "The statement returns no columns");
	}
	if (column < 1 || column > s->ird->count) {
		return diag_add(&s->head, "07009", 0, "Invalid column number");
	}
	switch (field) { /* ODBC 2 */
		case SQL_COLUMN_NAME: field = SQL_DESC_NAME; break;
		case SQL_COLUMN_LENGTH: field = SQL_DESC_OCTET_LENGTH; break;
		case SQL_COLUMN_PRECISION: field = SQL_DESC_LENGTH; break;
		case SQL_COLUMN_SCALE: field = SQL_DESC_SCALE; break;
		case SQL_COLUMN_NULLABLE: field = SQL_DESC_NULLABLE; break;
		default: break;
	}
	switch (field) {
		case SQL_DESC_NAME: case SQL_DESC_LABEL: case SQL_DESC_BASE_COLUMN_NAME: case SQL_DESC_BASE_TABLE_NAME:
		case SQL_DESC_TABLE_NAME: case SQL_DESC_CATALOG_NAME: case SQL_DESC_SCHEMA_NAME: case SQL_DESC_TYPE_NAME:
		case SQL_DESC_LOCAL_TYPE_NAME: case SQL_DESC_LITERAL_PREFIX: case SQL_DESC_LITERAL_SUFFIX:
			rc = desc_get_field(s->ird, (SQLSMALLINT)column, (SQLSMALLINT)field, text, size, &n);
			if (length) {
				*length = (SQLSMALLINT)n;
			}
			break;
		case SQL_DESC_DATA_PTR: case SQL_DESC_INDICATOR_PTR: case SQL_DESC_OCTET_LENGTH_PTR:
			return diag_add(&s->head, "HY091", 0, "Invalid descriptor field %d", field);
		default:
			rc = desc_get_field(s->ird, (SQLSMALLINT)column, (SQLSMALLINT)field, &out, 0, &n);
			if (SQL_SUCCEEDED(rc) && number) {
				*number = n == 2 ? out.s : n == 4 ? out.i : out.l;
			}
	}
	diag_move(&s->ird->head, &s->head);
	return rc;
}
