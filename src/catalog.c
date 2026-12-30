/*
 * fourd-odbc - catalogue functions, from 4D's _USER_ tables.
 *
 * The tables are read whole and filtered here: 4D compares text by its own
 * rules, and ODBC's patterns have theirs. The results have exactly the columns
 * of the ODBC 3 specification.
 *
 * Copyright (c) 2026 Keisuke Miyako
 * SPDX-License-Identifier: MIT
 */
#include "driver.h"

#define LONG_TEXT 1073741823 /* characters */
#define LONG_BYTES 2147483647

static const FourdType types[] = {
	/* catalogue, name, ODBC, size, octets, digits, radix, literals, parameters, searchable */
	{1, "BOOLEAN", SQL_BIT, 1, 1, -1, -1, NULL, NULL, NULL, SQL_PRED_BASIC},
	{3, "SMALLINT", SQL_SMALLINT, 5, 2, 0, 10, NULL, NULL, NULL, SQL_PRED_BASIC},
	{4, "INT", SQL_INTEGER, 10, 4, 0, 10, NULL, NULL, NULL, SQL_PRED_BASIC},
	{5, "INT64", SQL_BIGINT, 19, 8, 0, 10, NULL, NULL, NULL, SQL_PRED_BASIC},
	{6, "REAL", SQL_DOUBLE, 53, 8, -1, 2, NULL, NULL, NULL, SQL_PRED_BASIC},
	{7, "FLOAT", SQL_DOUBLE, 53, 8, -1, 2, NULL, NULL, NULL, SQL_PRED_BASIC},
	{8, "TIMESTAMP", SQL_TYPE_DATE, 10, 6, -1, -1, "'", "'", NULL, SQL_PRED_BASIC},
	{9, "INTERVAL", SQL_TYPE_TIME, 12, 6, 3, -1, "'", "'", NULL, SQL_PRED_BASIC},
	{10, "VARCHAR", SQL_WVARCHAR, 0, 0, -1, -1, "'", "'", "length", SQL_SEARCHABLE},
	{12, "PICTURE", SQL_LONGVARBINARY, LONG_BYTES, LONG_BYTES, -1, -1, NULL, NULL, NULL, SQL_PRED_NONE},
	{13, "UUID", SQL_WVARCHAR, 32, 64, -1, -1, "'", "'", NULL, SQL_PRED_BASIC},
	{14, "CLOB", SQL_WLONGVARCHAR, LONG_TEXT, LONG_BYTES - 1, -1, -1, "'", "'", NULL, SQL_SEARCHABLE},
	{18, "BLOB", SQL_LONGVARBINARY, LONG_BYTES, LONG_BYTES, -1, -1, NULL, NULL, NULL, SQL_PRED_NONE},
	{21, "OBJECT", SQL_LONGVARBINARY, LONG_BYTES, LONG_BYTES, -1, -1, NULL, NULL, NULL, SQL_PRED_NONE},
};
/* 4D's Date keeps a time that SQL gives it, so this is not a lie; the column is
 * described as SQL_TYPE_DATE all the same. */
static const FourdType timestamp_type =
	{0, "TIMESTAMP", SQL_TYPE_TIMESTAMP, 23, 16, 3, -1, "'", "'", NULL, SQL_PRED_BASIC};
#define TYPE_COUNT ((int)(sizeof(types) / sizeof(types[0])))

const FourdType *type_of_catalog(int fourd_type)
{
	int i;

	for (i = 0; i < TYPE_COUNT; i++) {
		if (types[i].fourd_type == fourd_type) {
			return &types[i];
		}
	}
	return type_of_catalog(14);
}

const FourdType *type_of_wire(FOURD_TYPE type)
{
	switch (type) {
		case VK_BOOLEAN: return type_of_catalog(1);
		case VK_BYTE:
		case VK_WORD: return type_of_catalog(3);
		case VK_LONG: return type_of_catalog(4);
		case VK_LONG8: return type_of_catalog(5);
		case VK_REAL: return type_of_catalog(6);
		case VK_FLOAT: return type_of_catalog(7);
		case VK_TIME: return type_of_catalog(8);
		case VK_TIMESTAMP: return &timestamp_type;
		case VK_DURATION: return type_of_catalog(9);
		case VK_STRING: return type_of_catalog(10);
		case VK_IMAGE: return type_of_catalog(12);
		case VK_BLOB: return type_of_catalog(18);
		case VK_BLOB_OBJ: return type_of_catalog(21);
		default: return type_of_catalog(14);
	}
}

SQLSMALLINT visible_type(const Dbc *dbc, SQLSMALLINT type)
{
	if (dbc->env->odbc_version == SQL_OV_ODBC2) {
		switch (type) {
			case SQL_TYPE_DATE: return SQL_DATE;
			case SQL_TYPE_TIME: return SQL_TIME;
			case SQL_TYPE_TIMESTAMP: return SQL_TIMESTAMP;
			default: break;
		}
	}
	return type;
}

/* ------------------------------------------------------------------------ */
/* Reading from 4D                                                          */
/* ------------------------------------------------------------------------ */

typedef struct {
	int columns;
	size_t rows, capacity;
	char **cells; /* UTF-8; NULL is SQL's NULL */
} Grid;

static void grid_free(Grid *grid)
{
	size_t i;

	for (i = 0; i < grid->rows * (size_t)grid->columns; i++) {
		free(grid->cells[i]);
	}
	free(grid->cells);
	memset(grid, 0, sizeof(*grid));
}

static bool grid_read(Dbc *dbc, Head *head, const char *sql, Grid *grid)
{
	FOURD_RESULT *result = wire_execute(dbc, head, sql, NULL, 0);
	int i, status;

	memset(grid, 0, sizeof(*grid));
	if (!result) {
		if (dbc->depth && !dbc->transaction_failed && wire_is_connected(dbc)) {
			abandon_transaction(dbc, head);
		}
		return false;
	}
	grid->columns = fourd_num_columns(result);
	while ((status = wire_next_row(dbc, head, result)) > 0) {
		if (grid->rows == grid->capacity) {
			grid->capacity = grid->capacity ? grid->capacity * 2 : 64;
			grid->cells = xrealloc(grid->cells, grid->capacity * (size_t)grid->columns * sizeof(char *));
		}
		for (i = 0; i < grid->columns; i++) {
			char *text = NULL;
			int length = 0;

			if (!fourd_field_is_null(result, (unsigned int)i)) {
				fourd_field_to_utf8(result, (unsigned int)i, &text, &length);
			}
			grid->cells[grid->rows * (size_t)grid->columns + (size_t)i] = text;
		}
		grid->rows++;
	}
	wire_free_result(dbc, result);
	if (status < 0) {
		grid_free(grid);
		return false;
	}
	return true;
}

static const char *cell(const Grid *grid, size_t row, int column)
{
	const char *text = grid->cells[row * (size_t)grid->columns + (size_t)column];

	return text ? text : "";
}

static int number(const Grid *grid, size_t row, int column)
{
	return atoi(cell(grid, row, column));
}

/* ------------------------------------------------------------------------ */
/* Building a result                                                        */
/* ------------------------------------------------------------------------ */

void catalog_free(Catalog *c)
{
	size_t i;

	if (c) {
		for (i = 0; i < c->row_count * (size_t)c->column_count; i++) {
			free(c->cells[i].text);
		}
		free(c->cells);
		free(c);
	}
}

static Catalog *catalog_new(const CatColumn *columns, int count)
{
	Catalog *c = xcalloc(1, sizeof(*c));

	c->columns = columns;
	c->column_count = count;
	return c;
}
#define NEW(columns) catalog_new(columns, (int)(sizeof(columns) / sizeof((columns)[0])))

static void add_row(Catalog *c)
{
	size_t i, n = (size_t)c->column_count;

	if (c->row_count == c->capacity) {
		c->capacity = c->capacity ? c->capacity * 2 : 32;
		c->cells = xrealloc(c->cells, c->capacity * n * sizeof(*c->cells));
	}
	for (i = 0; i < n; i++) {
		struct CatCell *new_cell = &c->cells[c->row_count * n + i];

		new_cell->text = NULL;
		new_cell->number = 0;
		new_cell->is_null = true;
	}
	c->row_count++;
}

/* Columns are counted from 1, as in the specification. */
static void put(Catalog *c, int column, const char *text)
{
	struct CatCell *target = &c->cells[(c->row_count - 1) * (size_t)c->column_count + (size_t)column - 1];

	target->text = xstrdup(text);
	target->is_null = text == NULL;
}

static void put_number(Catalog *c, int column, int64_t value)
{
	struct CatCell *target = &c->cells[(c->row_count - 1) * (size_t)c->column_count + (size_t)column - 1];

	target->number = value;
	target->is_null = false;
}

/* Sorts by up to five columns; 0 ends the list. Stable, and short. */
static int compare_rows(const Catalog *c, const struct CatCell *a, const struct CatCell *b, const int order[5])
{
	int i, d = 0;

	for (i = 0; i < 5 && order[i] && !d; i++) {
		const struct CatCell *x = &a[order[i] - 1], *y = &b[order[i] - 1];

		if (x->is_null || y->is_null) {
			d = (int)y->is_null - (int)x->is_null;
		} else if (c->columns[order[i] - 1].type == SQL_WVARCHAR) {
			d = strcmp(x->text, y->text);
		} else {
			d = x->number < y->number ? -1 : x->number > y->number;
		}
	}
	return d;
}

static void merge_sort(const Catalog *c, struct CatCell **rows, struct CatCell **scratch, size_t count, const int order[5])
{
	size_t half = count / 2, i = 0, j = half, k = 0;

	if (count < 2) {
		return;
	}
	merge_sort(c, rows, scratch, half, order);
	merge_sort(c, rows + half, scratch, count - half, order);
	while (i < half && j < count) {
		scratch[k++] = compare_rows(c, rows[i], rows[j], order) <= 0 ? rows[i++] : rows[j++];
	}
	while (i < half) {
		scratch[k++] = rows[i++];
	}
	memcpy(rows, scratch, k * sizeof(*rows));
}

static SQLRETURN finish(Stmt *s, Catalog *c, const int order[5])
{
	size_t n = (size_t)c->column_count, i;

	if (c->row_count > 1) {
		struct CatCell **rows = xcalloc(c->row_count, sizeof(*rows));
		struct CatCell **scratch = xcalloc(c->row_count, sizeof(*rows));
		struct CatCell *sorted = xcalloc(c->capacity * n, sizeof(*sorted));

		for (i = 0; i < c->row_count; i++) {
			rows[i] = &c->cells[i * n];
		}
		merge_sort(c, rows, scratch, c->row_count, order);
		for (i = 0; i < c->row_count; i++) {
			memcpy(&sorted[i * n], rows[i], n * sizeof(*sorted));
		}
		free(c->cells);
		c->cells = sorted;
		free(rows);
		free(scratch);
	}
	stmt_set_catalog(s, c);
	return SQL_SUCCESS;
}

/* ------------------------------------------------------------------------ */
/* Matching names                                                           */
/* ------------------------------------------------------------------------ */

static size_t character(const char *text)
{
	size_t n = 1;

	while (((unsigned char)text[n] & 0xC0) == 0x80) {
		n++;
	}
	return n;
}

static bool like(const char *text, const char *pattern)
{
	while (*pattern) {
		if (*pattern == '%') {
			while (*pattern == '%') {
				pattern++;
			}
			if (!*pattern) {
				return true;
			}
			for (; *text; text += character(text)) {
				if (like(text, pattern)) {
					return true;
				}
			}
			return false;
		}
		if (!*text) {
			return false;
		}
		if (*pattern == '_') {
			text += character(text);
			pattern++;
			continue;
		}
		if (*pattern == '\\' && pattern[1]) {
			pattern++;
		}
		if (ascii_ncasecmp(text, pattern, 1) != 0) {
			return false;
		}
		text++;
		pattern++;
	}
	return !*text;
}

/* An ordinary argument: the name itself, maybe quoted. */
static bool same_name(const char *text, const char *name)
{
	size_t n = strlen(name);

	while (n && name[n - 1] == ' ') {
		n--;
	}
	if (n >= 2 && ((name[0] == '"' && name[n - 1] == '"') || (name[0] == '[' && name[n - 1] == ']'))) {
		name++;
		n -= 2;
	}
	return strlen(text) == n && ascii_ncasecmp(text, name, n) == 0;
}

static bool matches(const Stmt *s, const char *text, const char *pattern)
{
	return !pattern || (s->metadata_id ? same_name(text, pattern) : like(text, pattern));
}

/* ------------------------------------------------------------------------ */
/* Lengths of Alpha fields                                                  */
/* ------------------------------------------------------------------------ */

struct Columns {
	Grid grid;
};

void columns_free(struct Columns *columns)
{
	if (columns) {
		grid_free(&columns->grid);
		free(columns);
	}
}

/* 4D counts the bytes of UTF-16. */
static int characters_of(int fourd_type, int data_length)
{
	return fourd_type == 13 ? 32 : data_length / 2;
}

/* -1: there is no such column; 0: it has no length */
int column_length(Dbc *dbc, const char *table, const char *column)
{
	size_t i;

	if (!dbc->columns) {
		Head ignored_errors = {0};

		ignored_errors.type = SQL_HANDLE_DBC;
		dbc->columns = xcalloc(1, sizeof(*dbc->columns));
		grid_read(dbc, &ignored_errors, "SELECT TABLE_NAME, COLUMN_NAME, DATA_TYPE, DATA_LENGTH FROM _USER_COLUMNS",
			&dbc->columns->grid);
		diag_clear(&ignored_errors);
	}
	for (i = 0; i < dbc->columns->grid.rows; i++) {
		const Grid *grid = &dbc->columns->grid;

		if (ascii_casecmp(cell(grid, i, 1), column) == 0 && ascii_casecmp(cell(grid, i, 0), table) == 0) {
			return characters_of(number(grid, i, 2), number(grid, i, 3));
		}
	}
	return -1;
}

/* ------------------------------------------------------------------------ */
/* The functions                                                            */
/* ------------------------------------------------------------------------ */

#define NAME(name) {name, SQL_WVARCHAR, 255}
#define SMALL(name) {name, SQL_SMALLINT, 0}
#define INTEGER(name) {name, SQL_INTEGER, 0}

static bool is_everything(const char *text)
{
	return !text || !*text || strcmp(text, "%") == 0;
}

/* "TABLE,VIEW" or "'TABLE', 'VIEW'" */
static bool type_wanted(const char *list, const char *type)
{
	size_t n = strlen(type);

	if (is_everything(list)) {
		return true;
	}
	while (*list) {
		size_t length;

		list += strspn(list, " ,'");
		length = strcspn(list, ",'");
		while (length && list[length - 1] == ' ') {
			length--;
		}
		if (length == n && ascii_ncasecmp(list, type, n) == 0) {
			return true;
		}
		list += strcspn(list, ",");
	}
	return false;
}

static void add_tables(Stmt *s, Catalog *c, const Grid *grid, const char *pattern, const char *type)
{
	size_t i;

	for (i = 0; i < grid->rows; i++) {
		if (matches(s, cell(grid, i, 0), pattern)) {
			add_row(c);
			put(c, 3, cell(grid, i, 0));
			put(c, 4, type);
		}
	}
}

SQLRETURN catalog_tables(Stmt *s, const char *catalog, const char *schema, const char *table, const char *kinds)
{
	static const CatColumn columns[] = {
		NAME("TABLE_CAT"), NAME("TABLE_SCHEM"), NAME("TABLE_NAME"), NAME("TABLE_TYPE"), NAME("REMARKS"),
	};
	static const int order[5] = {4, 1, 2, 3, 0};
	Catalog *c = NEW(columns);
	bool no_table = table && !*table, no_schema = schema && !*schema, no_catalog = catalog && !*catalog;
	Grid grid;

	/* Three questions of their own: which catalogues, schemas, types are there? */
	if ((catalog && strcmp(catalog, "%") == 0 && no_schema && no_table) || (schema && strcmp(schema, "%") == 0 && no_catalog && no_table)) {
		return finish(s, c, order);
	}
	if (kinds && strcmp(kinds, "%") == 0 && no_catalog && no_schema && no_table) {
		add_row(c);
		put(c, 4, "TABLE");
		add_row(c);
		put(c, 4, "VIEW");
		return finish(s, c, order);
	}
	if (is_everything(catalog) && is_everything(schema)) {
		if (type_wanted(kinds, "TABLE")) {
			if (!grid_read(s->dbc, &s->head, "SELECT TABLE_NAME FROM _USER_TABLES", &grid)) {
				catalog_free(c);
				return SQL_ERROR;
			}
			add_tables(s, c, &grid, table, "TABLE");
			grid_free(&grid);
		}
		if (type_wanted(kinds, "VIEW")) {
			if (!grid_read(s->dbc, &s->head, "SELECT VIEW_NAME FROM _USER_VIEWS", &grid)) {
				catalog_free(c);
				return SQL_ERROR;
			}
			add_tables(s, c, &grid, table, "VIEW");
			grid_free(&grid);
		}
	}
	return finish(s, c, order);
}

static void put_column_type(Catalog *c, const Stmt *s, int fourd_type, int data_length)
{
	const FourdType *type = type_of_catalog(fourd_type);
	SQLSMALLINT verbose, code;
	int size = type->column_size, octets = type->octet_length;

	if (type->sql_type == SQL_WVARCHAR && !size) {
		size = characters_of(fourd_type, data_length);
		size = size ? size : (int)s->dbc->settings.max_varchar;
		octets = size * 2;
	}
	split_type(type->sql_type, &verbose, &code);
	put_number(c, 5, visible_type(s->dbc, type->sql_type));
	put(c, 6, type->name);
	put_number(c, 7, size);
	put_number(c, 8, octets);
	if (type->decimal_digits >= 0) {
		put_number(c, 9, type->decimal_digits);
	}
	if (type->radix >= 0) {
		put_number(c, 10, type->radix);
	}
	put_number(c, 14, verbose);
	if (code) {
		put_number(c, 15, code);
	}
	if (is_character_type(type->sql_type) || is_binary_type(type->sql_type)) {
		put_number(c, 16, octets);
	}
}

SQLRETURN catalog_columns(Stmt *s, const char *table, const char *column)
{
	static const CatColumn columns[] = {
		NAME("TABLE_CAT"), NAME("TABLE_SCHEM"), NAME("TABLE_NAME"), NAME("COLUMN_NAME"), SMALL("DATA_TYPE"),
		NAME("TYPE_NAME"), INTEGER("COLUMN_SIZE"), INTEGER("BUFFER_LENGTH"), SMALL("DECIMAL_DIGITS"),
		SMALL("NUM_PREC_RADIX"), SMALL("NULLABLE"), NAME("REMARKS"), NAME("COLUMN_DEF"), SMALL("SQL_DATA_TYPE"),
		SMALL("SQL_DATETIME_SUB"), INTEGER("CHAR_OCTET_LENGTH"), INTEGER("ORDINAL_POSITION"), NAME("IS_NULLABLE"),
	};
	static const int order[5] = {1, 2, 3, 17, 0};
	static const char *const queries[] = {
		"SELECT TABLE_NAME, COLUMN_NAME, DATA_TYPE, DATA_LENGTH, NULLABLE, COLUMN_ID FROM _USER_COLUMNS",
		"SELECT VIEW_NAME, COLUMN_NAME, DATA_TYPE, DATA_LENGTH, NULLABLE FROM _USER_VIEW_COLUMNS",
	};
	Catalog *c = NEW(columns);
	int q;

	for (q = 0; q < 2; q++) {
		Grid grid;
		size_t i, j;

		if (!grid_read(s->dbc, &s->head, queries[q], &grid)) {
			catalog_free(c);
			return SQL_ERROR;
		}
		for (i = 0; i < grid.rows; i++) {
			int position = 1;

			if (!matches(s, cell(&grid, i, 0), table) || !matches(s, cell(&grid, i, 1), column)) {
				continue;
			}
			/* COLUMN_ID has gaps where columns were deleted; a view has no
			 * numbers but lists its columns in order. */
			for (j = 0; j < grid.rows; j++) {
				position += strcmp(cell(&grid, j, 0), cell(&grid, i, 0)) == 0
					&& (q ? j < i : number(&grid, j, 5) < number(&grid, i, 5));
			}
			add_row(c);
			put(c, 3, cell(&grid, i, 0));
			put(c, 4, cell(&grid, i, 1));
			put_column_type(c, s, number(&grid, i, 2), number(&grid, i, 3));
			/* For the columns of a view 4D says "not nullable" even if they are. */
			put_number(c, 11, q ? SQL_NULLABLE_UNKNOWN : number(&grid, i, 4) ? SQL_NULLABLE : SQL_NO_NULLS);
			put_number(c, 17, position);
			put(c, 18, q ? "" : number(&grid, i, 4) ? "YES" : "NO");
		}
		grid_free(&grid);
	}
	return finish(s, c, order);
}

typedef struct {
	Grid constraints; /* CONSTRAINT_ID, NAME, TYPE, TABLE_NAME, RELATED_TABLE_NAME, DELETE_RULE */
	Grid columns; /* CONSTRAINT_ID, COLUMN_NAME, COLUMN_POSITION, RELATED_COLUMN_NAME */
} Constraints;

static void free_constraints(Constraints *k)
{
	grid_free(&k->constraints);
	grid_free(&k->columns);
}

static bool read_constraints(Stmt *s, Constraints *k)
{
	memset(k, 0, sizeof(*k));
	if (grid_read(s->dbc, &s->head,
			"SELECT CONSTRAINT_ID, CONSTRAINT_NAME, CONSTRAINT_TYPE, TABLE_NAME, RELATED_TABLE_NAME, DELETE_RULE FROM _USER_CONSTRAINTS",
			&k->constraints)
		&& grid_read(s->dbc, &s->head,
			"SELECT CONSTRAINT_ID, COLUMN_NAME, COLUMN_POSITION, RELATED_COLUMN_NAME FROM _USER_CONS_COLUMNS", &k->columns)) {
		return true;
	}
	free_constraints(k);
	return false;
}

static const char *name_or_null(const char *text)
{
	return *text ? text : NULL;
}

SQLRETURN catalog_primary_keys(Stmt *s, const char *table)
{
	static const CatColumn columns[] = {
		NAME("TABLE_CAT"), NAME("TABLE_SCHEM"), NAME("TABLE_NAME"), NAME("COLUMN_NAME"), SMALL("KEY_SEQ"), NAME("PK_NAME"),
	};
	static const int order[5] = {1, 2, 3, 5, 0};
	Constraints k;
	Catalog *c;
	size_t i, j;

	if (!table) {
		return diag_add(&s->head, "HY009", 0, "A table name is required");
	}
	if (!read_constraints(s, &k)) {
		return SQL_ERROR;
	}
	c = NEW(columns);
	for (i = 0; i < k.constraints.rows; i++) {
		if (strcmp(cell(&k.constraints, i, 2), "P") != 0 || !same_name(cell(&k.constraints, i, 3), table)) {
			continue;
		}
		for (j = 0; j < k.columns.rows; j++) {
			if (strcmp(cell(&k.columns, j, 0), cell(&k.constraints, i, 0)) == 0) {
				add_row(c);
				put(c, 3, cell(&k.constraints, i, 3));
				put(c, 4, cell(&k.columns, j, 1));
				put_number(c, 5, number(&k.columns, j, 2));
				put(c, 6, name_or_null(cell(&k.constraints, i, 1)));
			}
		}
	}
	free_constraints(&k);
	return finish(s, c, order);
}

SQLRETURN catalog_foreign_keys(Stmt *s, const char *primary, const char *foreign)
{
	static const CatColumn columns[] = {
		NAME("PKTABLE_CAT"), NAME("PKTABLE_SCHEM"), NAME("PKTABLE_NAME"), NAME("PKCOLUMN_NAME"),
		NAME("FKTABLE_CAT"), NAME("FKTABLE_SCHEM"), NAME("FKTABLE_NAME"), NAME("FKCOLUMN_NAME"),
		SMALL("KEY_SEQ"), SMALL("UPDATE_RULE"), SMALL("DELETE_RULE"), NAME("FK_NAME"), NAME("PK_NAME"),
		SMALL("DEFERRABILITY"),
	};
	/* by the table that was not asked for; the names keep two keys apart */
	static const int by_foreign[5] = {7, 12, 9, 0, 0}, by_primary[5] = {3, 12, 9, 0, 0};
	Constraints k;
	Catalog *c;
	size_t i, j, p;

	if (!primary && !foreign) {
		return diag_add(&s->head, "HY009", 0, "A table name is required");
	}
	if (!read_constraints(s, &k)) {
		return SQL_ERROR;
	}
	c = NEW(columns);
	for (i = 0; i < k.constraints.rows; i++) {
		const char *key_name = NULL;

		if (strcmp(cell(&k.constraints, i, 2), "R") != 0
				|| (primary && !same_name(cell(&k.constraints, i, 4), primary))
				|| (foreign && !same_name(cell(&k.constraints, i, 3), foreign))) {
			continue;
		}
		for (p = 0; p < k.constraints.rows; p++) {
			if (strcmp(cell(&k.constraints, p, 2), "P") == 0
					&& strcmp(cell(&k.constraints, p, 3), cell(&k.constraints, i, 4)) == 0) {
				key_name = name_or_null(cell(&k.constraints, p, 1));
			}
		}
		for (j = 0; j < k.columns.rows; j++) {
			if (strcmp(cell(&k.columns, j, 0), cell(&k.constraints, i, 0)) == 0) {
				add_row(c);
				put(c, 3, cell(&k.constraints, i, 4));
				put(c, 4, cell(&k.columns, j, 3));
				put(c, 7, cell(&k.constraints, i, 3));
				put(c, 8, cell(&k.columns, j, 1));
				put_number(c, 9, number(&k.columns, j, 2));
				put_number(c, 10, SQL_NO_ACTION);
				put_number(c, 11, ascii_casecmp(cell(&k.constraints, i, 5), "CASCADE") == 0 ? SQL_CASCADE : SQL_NO_ACTION);
				put(c, 12, name_or_null(cell(&k.constraints, i, 1)));
				put(c, 13, key_name);
				put_number(c, 14, SQL_NOT_DEFERRABLE);
			}
		}
	}
	free_constraints(&k);
	return finish(s, c, primary ? by_foreign : by_primary);
}

SQLRETURN catalog_statistics(Stmt *s, const char *table, bool unique_only)
{
	static const CatColumn columns[] = {
		NAME("TABLE_CAT"), NAME("TABLE_SCHEM"), NAME("TABLE_NAME"), SMALL("NON_UNIQUE"), NAME("INDEX_QUALIFIER"),
		NAME("INDEX_NAME"), SMALL("TYPE"), SMALL("ORDINAL_POSITION"), NAME("COLUMN_NAME"), {"ASC_OR_DESC", SQL_WVARCHAR, 1},
		INTEGER("CARDINALITY"), INTEGER("PAGES"), NAME("FILTER_CONDITION"),
	};
	static const int order[5] = {4, 7, 5, 6, 8};
	Grid indexes, parts;
	Catalog *c;
	size_t i, j;

	if (!table) {
		return diag_add(&s->head, "HY009", 0, "A table name is required");
	}
	if (!grid_read(s->dbc, &s->head, "SELECT INDEX_UUID, INDEX_NAME, TABLE_NAME, UNIQUENESS, KEYWORD FROM _USER_INDEXES", &indexes)) {
		return SQL_ERROR;
	}
	if (!grid_read(s->dbc, &s->head, "SELECT INDEX_UUID, COLUMN_NAME, COLUMN_POSITION, TABLE_NAME FROM _USER_IND_COLUMNS", &parts)) {
		grid_free(&indexes);
		return SQL_ERROR;
	}
	c = NEW(columns);
	for (i = 0; i < indexes.rows; i++) {
		bool unique = number(&indexes, i, 3) != 0;

		if (!same_name(cell(&indexes, i, 2), table) || (unique_only && !unique) || number(&indexes, i, 4)) {
			continue; /* an index of keywords is of no use to a query planner */
		}
		for (j = 0; j < parts.rows; j++) {
			if (strcmp(cell(&parts, j, 0), cell(&indexes, i, 0)) == 0) {
				const char *name = cell(&indexes, i, 1);

				add_row(c);
				put(c, 3, cell(&indexes, i, 2));
				put_number(c, 4, unique ? SQL_FALSE : SQL_TRUE);
				/* Automatic indexes have no name, but programs need one. */
				put(c, 6, *name ? name : cell(&indexes, i, 0));
				put_number(c, 7, SQL_INDEX_OTHER);
				put_number(c, 8, number(&parts, j, 2));
				put(c, 9, cell(&parts, j, 1));
				put(c, 10, "A");
			}
		}
	}
	grid_free(&indexes);
	grid_free(&parts);
	return finish(s, c, order);
}

/* The best way to find a row again is its primary key. */
SQLRETURN catalog_special_columns(Stmt *s, SQLUSMALLINT kind, const char *table, SQLUSMALLINT nullable)
{
	static const CatColumn columns[] = {
		SMALL("SCOPE"), NAME("COLUMN_NAME"), SMALL("DATA_TYPE"), NAME("TYPE_NAME"), INTEGER("COLUMN_SIZE"),
		INTEGER("BUFFER_LENGTH"), SMALL("DECIMAL_DIGITS"), SMALL("PSEUDO_COLUMN"),
	};
	static const int order[5] = {1, 0, 0, 0, 0};
	Catalog *c;
	Grid fields;
	Constraints k;
	size_t i, j, f;
	int position;

	(void)nullable; /* a primary key never is */
	if (kind != SQL_BEST_ROWID && kind != SQL_ROWVER) {
		return diag_add(&s->head, "HY097", 0, "Invalid column type");
	}
	if (!table) {
		return diag_add(&s->head, "HY009", 0, "A table name is required");
	}
	if (kind == SQL_ROWVER) {
		return finish(s, NEW(columns), order);
	}
	if (!read_constraints(s, &k)) {
		return SQL_ERROR;
	}
	if (!grid_read(s->dbc, &s->head, "SELECT TABLE_NAME, COLUMN_NAME, DATA_TYPE, DATA_LENGTH FROM _USER_COLUMNS", &fields)) {
		free_constraints(&k);
		return SQL_ERROR;
	}
	c = NEW(columns);
	for (i = 0; i < k.constraints.rows; i++) {
		if (strcmp(cell(&k.constraints, i, 2), "P") != 0 || !same_name(cell(&k.constraints, i, 3), table)) {
			continue;
		}
		for (position = 1; position <= (int)k.columns.rows; position++) {
			for (j = 0; j < k.columns.rows; j++) {
				if (number(&k.columns, j, 2) != position || strcmp(cell(&k.columns, j, 0), cell(&k.constraints, i, 0)) != 0) {
					continue;
				}
				for (f = 0; f < fields.rows; f++) {
					const FourdType *type = type_of_catalog(number(&fields, f, 2));
					int size = type->column_size, octets = type->octet_length;

					if (strcmp(cell(&fields, f, 0), cell(&k.constraints, i, 3)) != 0
							|| strcmp(cell(&fields, f, 1), cell(&k.columns, j, 1)) != 0) {
						continue;
					}
					if (type->sql_type == SQL_WVARCHAR && !size) {
						size = characters_of(type->fourd_type, number(&fields, f, 3));
						size = size ? size : (int)s->dbc->settings.max_varchar;
						octets = size * 2;
					}
					add_row(c);
					put_number(c, 1, SQL_SCOPE_SESSION);
					put(c, 2, cell(&fields, f, 1));
					put_number(c, 3, visible_type(s->dbc, type->sql_type));
					put(c, 4, type->name);
					put_number(c, 5, size);
					put_number(c, 6, octets);
					if (type->decimal_digits >= 0) {
						put_number(c, 7, type->decimal_digits);
					}
					put_number(c, 8, SQL_PC_NOT_PSEUDO);
				}
			}
		}
	}
	free_constraints(&k);
	grid_free(&fields);
	return finish(s, c, order);
}

static void add_type(Stmt *s, Catalog *c, const FourdType *type, SQLSMALLINT wanted)
{
	SQLSMALLINT verbose, code, sql_type = visible_type(s->dbc, type->sql_type);
	bool number_like = type->radix >= 0;

	if (wanted != SQL_ALL_TYPES && wanted != sql_type && wanted != type->sql_type) {
		return;
	}
	split_type(type->sql_type, &verbose, &code);
	add_row(c);
	put(c, 1, type->name);
	put_number(c, 2, sql_type);
	put_number(c, 3, type->column_size ? type->column_size : 255);
	put(c, 4, type->prefix);
	put(c, 5, type->suffix);
	put(c, 6, type->create_params);
	put_number(c, 7, SQL_NULLABLE);
	put_number(c, 8, is_character_type(type->sql_type) ? SQL_TRUE : SQL_FALSE);
	put_number(c, 9, type->searchable);
	if (number_like) {
		put_number(c, 10, SQL_FALSE);
		put_number(c, 12, SQL_FALSE);
	}
	put_number(c, 11, SQL_FALSE);
	put(c, 13, type->name);
	if (type->decimal_digits >= 0) {
		put_number(c, 14, 0);
		put_number(c, 15, type->decimal_digits);
	}
	put_number(c, 16, verbose);
	if (code) {
		put_number(c, 17, code);
	}
	if (number_like) {
		put_number(c, 18, type->radix);
	}
}

SQLRETURN catalog_type_info(Stmt *s, SQLSMALLINT wanted)
{
	static const CatColumn columns[] = {
		NAME("TYPE_NAME"), SMALL("DATA_TYPE"), INTEGER("COLUMN_SIZE"), NAME("LITERAL_PREFIX"), NAME("LITERAL_SUFFIX"),
		NAME("CREATE_PARAMS"), SMALL("NULLABLE"), SMALL("CASE_SENSITIVE"), SMALL("SEARCHABLE"), SMALL("UNSIGNED_ATTRIBUTE"),
		SMALL("FIXED_PREC_SCALE"), SMALL("AUTO_UNIQUE_VALUE"), NAME("LOCAL_TYPE_NAME"), SMALL("MINIMUM_SCALE"),
		SMALL("MAXIMUM_SCALE"), SMALL("SQL_DATA_TYPE"), SMALL("SQL_DATETIME_SUB"), INTEGER("NUM_PREC_RADIX"),
		SMALL("INTERVAL_PRECISION"),
	};
	static const int order[5] = {2, 0, 0, 0, 0};
	/* The closest match of a type comes first: a BLOB before a PICTURE. FLOAT
	 * makes a REAL, and an OBJECT cannot be made in SQL. */
	static const int listed[] = {1, 3, 4, 5, 6, 8, 9, 10, 13, 14, 18, 12};
	Catalog *c = NEW(columns);
	size_t i;

	for (i = 0; i < sizeof(listed) / sizeof(listed[0]); i++) {
		add_type(s, c, type_of_catalog(listed[i]), wanted);
	}
	add_type(s, c, &timestamp_type, wanted);
	return finish(s, c, order);
}

/* 4D shows neither its methods nor its access rights in the catalogue. */
SQLRETURN catalog_empty(Stmt *s, EmptyKind kind)
{
	static const CatColumn procedures[] = {
		NAME("PROCEDURE_CAT"), NAME("PROCEDURE_SCHEM"), NAME("PROCEDURE_NAME"), SMALL("NUM_INPUT_PARAMS"),
		SMALL("NUM_OUTPUT_PARAMS"), SMALL("NUM_RESULT_SETS"), NAME("REMARKS"), SMALL("PROCEDURE_TYPE"),
	};
	static const CatColumn procedure_columns[] = {
		NAME("PROCEDURE_CAT"), NAME("PROCEDURE_SCHEM"), NAME("PROCEDURE_NAME"), NAME("COLUMN_NAME"), SMALL("COLUMN_TYPE"),
		SMALL("DATA_TYPE"), NAME("TYPE_NAME"), INTEGER("COLUMN_SIZE"), INTEGER("BUFFER_LENGTH"), SMALL("DECIMAL_DIGITS"),
		SMALL("NUM_PREC_RADIX"), SMALL("NULLABLE"), NAME("REMARKS"), NAME("COLUMN_DEF"), SMALL("SQL_DATA_TYPE"),
		SMALL("SQL_DATETIME_SUB"), INTEGER("CHAR_OCTET_LENGTH"), INTEGER("ORDINAL_POSITION"), NAME("IS_NULLABLE"),
	};
	static const CatColumn table_privileges[] = {
		NAME("TABLE_CAT"), NAME("TABLE_SCHEM"), NAME("TABLE_NAME"), NAME("GRANTOR"), NAME("GRANTEE"), NAME("PRIVILEGE"),
		NAME("IS_GRANTABLE"),
	};
	static const CatColumn column_privileges[] = {
		NAME("TABLE_CAT"), NAME("TABLE_SCHEM"), NAME("TABLE_NAME"), NAME("COLUMN_NAME"), NAME("GRANTOR"), NAME("GRANTEE"),
		NAME("PRIVILEGE"), NAME("IS_GRANTABLE"),
	};
	static const int order[5] = {0};

	return finish(s, kind == EMPTY_PROCEDURES ? NEW(procedures) : kind == EMPTY_PROCEDURE_COLUMNS ? NEW(procedure_columns)
		: kind == EMPTY_TABLE_PRIVILEGES ? NEW(table_privileges) : NEW(column_privileges), order);
}
