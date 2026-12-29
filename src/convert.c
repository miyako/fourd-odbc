/*
 * fourd-odbc - between SQL types and C types.
 *
 * Copyright (c) 2026 Keisuke Miyako
 * SPDX-License-Identifier: MIT
 */
#include "driver.h"

#include <errno.h>
#include <inttypes.h>
#include <math.h>
#include <time.h>

/* ODBC 2 knew the date types by other numbers. */
static SQLSMALLINT modern(SQLSMALLINT type)
{
	return type == SQL_C_DATE ? SQL_C_TYPE_DATE : type == SQL_C_TIME ? SQL_C_TYPE_TIME
		: type == SQL_C_TIMESTAMP ? SQL_C_TYPE_TIMESTAMP : type;
}

bool is_character_type(SQLSMALLINT type)
{
	return type == SQL_CHAR || type == SQL_VARCHAR || type == SQL_LONGVARCHAR
		|| type == SQL_WCHAR || type == SQL_WVARCHAR || type == SQL_WLONGVARCHAR;
}

bool is_binary_type(SQLSMALLINT type)
{
	return type == SQL_BINARY || type == SQL_VARBINARY || type == SQL_LONGVARBINARY;
}

SQLSMALLINT default_c_type(SQLSMALLINT type)
{
	switch (modern(type)) {
		case SQL_CHAR: case SQL_VARCHAR: case SQL_LONGVARCHAR: case SQL_DECIMAL: case SQL_NUMERIC: return SQL_C_CHAR;
		case SQL_BIT: return SQL_C_BIT;
		case SQL_TINYINT: return SQL_C_STINYINT;
		case SQL_SMALLINT: return SQL_C_SSHORT;
		case SQL_INTEGER: return SQL_C_SLONG;
		case SQL_BIGINT: return SQL_C_SBIGINT;
		case SQL_REAL: return SQL_C_FLOAT;
		case SQL_FLOAT: case SQL_DOUBLE: return SQL_C_DOUBLE;
		case SQL_BINARY: case SQL_VARBINARY: case SQL_LONGVARBINARY: return SQL_C_BINARY;
		case SQL_TYPE_DATE: return SQL_C_TYPE_DATE;
		case SQL_TYPE_TIME: return SQL_C_TYPE_TIME;
		case SQL_TYPE_TIMESTAMP: return SQL_C_TYPE_TIMESTAMP;
		case SQL_GUID: return SQL_C_GUID;
		default: return SQL_C_WCHAR;
	}
}

SQLLEN c_type_size(SQLSMALLINT c_type)
{
	switch (modern(c_type)) {
		case SQL_C_CHAR: case SQL_C_WCHAR: case SQL_C_BINARY: case SQL_C_DEFAULT: return 0;
		case SQL_C_BIT: case SQL_C_TINYINT: case SQL_C_STINYINT: case SQL_C_UTINYINT: return 1;
		case SQL_C_SHORT: case SQL_C_SSHORT: case SQL_C_USHORT: return 2;
		case SQL_C_LONG: case SQL_C_SLONG: case SQL_C_ULONG: case SQL_C_FLOAT: return 4;
		case SQL_C_SBIGINT: case SQL_C_UBIGINT: case SQL_C_DOUBLE: return 8;
		case SQL_C_NUMERIC: return sizeof(SQL_NUMERIC_STRUCT);
		case SQL_C_TYPE_DATE: return sizeof(SQL_DATE_STRUCT);
		case SQL_C_TYPE_TIME: return sizeof(SQL_TIME_STRUCT);
		case SQL_C_TYPE_TIMESTAMP: return sizeof(SQL_TIMESTAMP_STRUCT);
		case SQL_C_GUID: return sizeof(SQLGUID);
		default: return -1;
	}
}

bool is_stream_c_type(SQLSMALLINT c_type)
{
	return c_type == SQL_C_CHAR || c_type == SQL_C_WCHAR || c_type == SQL_C_BINARY;
}

static SQLRETURN no_conversion(Stmt *s)
{
	return diag_add(&s->head, "07006", 0, "There is no conversion between these types");
}

static SQLRETURN out_of_range(Stmt *s)
{
	return diag_add(&s->head, "22003", 0, "The number is out of range");
}

static SQLRETURN bad_text(Stmt *s, const char *what)
{
	return diag_add(&s->head, "22018", 0, "The text is not %s", what);
}

/* ------------------------------------------------------------------------ */
/* Dates and times as text                                                  */
/* ------------------------------------------------------------------------ */

static void format_time(char *buffer, size_t size, int64_t milliseconds)
{
	uint64_t ms = milliseconds < 0 ? 0 - (uint64_t)milliseconds : (uint64_t)milliseconds;
	int n = snprintf(buffer, size, "%s%02" PRIu64 ":%02u:%02u", milliseconds < 0 ? "-" : "",
		ms / 3600000, (unsigned int)(ms / 60000 % 60), (unsigned int)(ms / 1000 % 60));

	if (ms % 1000 && n > 0 && (size_t)n < size) {
		snprintf(buffer + n, size - (size_t)n, ".%03u", (unsigned int)(ms % 1000));
	}
}

static void format_date(char *buffer, size_t size, const Value *v, bool with_time)
{
	int n = snprintf(buffer, size, "%04d-%02u-%02u", v->year, v->month, v->day);

	if (with_time && n > 0 && (size_t)n + 1 < size) {
		buffer[n++] = ' ';
		format_time(buffer + n, size - (size_t)n, v->ms);
	}
}

/* Reads up to `most` digits; returns how many there were. */
static int digits(const char **p, int most, unsigned int *number)
{
	int n = 0;

	for (*number = 0; n < most && **p >= '0' && **p <= '9'; n++, (*p)++) {
		*number = *number * 10 + (unsigned int)(**p - '0');
	}
	return n;
}

static bool parse_time(const char **p, int64_t *ms, bool *cut)
{
	unsigned int h, m, sec = 0, fraction = 0;
	bool negative = **p == '-';
	int n;

	*p += negative;
	if (!digits(p, 7, &h) || *(*p)++ != ':' || !digits(p, 2, &m) || m > 59) {
		return false;
	}
	if (**p == ':') {
		(*p)++;
		if (!digits(p, 2, &sec) || sec > 59) {
			return false;
		}
		if (**p == '.') {
			(*p)++;
			for (n = digits(p, 3, &fraction); n < 3; n++) {
				fraction *= 10;
			}
			for (; **p >= '0' && **p <= '9'; (*p)++) {
				*cut = *cut || **p != '0';
			}
		}
	}
	*ms = ((int64_t)h * 3600 + m * 60 + sec) * 1000 + fraction;
	if (negative) {
		*ms = -*ms;
	}
	return true;
}

static bool valid_date(int year, unsigned int month, unsigned int day)
{
	static const unsigned char days[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
	bool leap = (year % 4 == 0 && year % 100 != 0) || year % 400 == 0;

	return month >= 1 && month <= 12 && day >= 1 && day <= days[month - 1] + (unsigned int)(leap && month == 2);
}

/* A date, a time, or both. Sets v->kind to V_DATE or V_TIME. */
static bool parse_datetime(const char *text, Value *v, bool *cut)
{
	const char *p = text + strspn(text, " ");
	unsigned int year;
	const char *start = p;
	int64_t ms = 0;

	*cut = false;
	if (digits(&p, 4, &year) == 4 && *p == '-') {
		p++;
		if (!digits(&p, 2, &v->month) || *p++ != '-' || !digits(&p, 2, &v->day) || !valid_date((int)year, v->month, v->day)) {
			return false;
		}
		v->kind = V_DATE;
		v->year = (int)year;
		if ((*p == ' ' || *p == 'T') && p[1] >= '0' && p[1] <= '9') {
			p++;
			if (!parse_time(&p, &ms, cut) || ms >= 86400000) {
				return false;
			}
		}
		v->ms = (unsigned int)ms;
	} else {
		p = start;
		if (!parse_time(&p, &v->i, cut)) {
			return false;
		}
		v->kind = V_TIME;
	}
	return p[strspn(p, " ")] == '\0';
}

/* ------------------------------------------------------------------------ */
/* Numbers                                                                  */
/* ------------------------------------------------------------------------ */

typedef struct {
	bool is_real;
	int64_t i;
	double r;
} Number;

static bool parse_number(const char *text, Number *number)
{
	char *end;
	const char *p = text + strspn(text, " ");
	size_t n;

	memset(number, 0, sizeof(*number));
	if (!*p || p[strspn(p, "0123456789+-.eE ")]) { /* no hexadecimal, "inf" or "nan" */
		return false;
	}
	n = strspn(p + (*p == '-' || *p == '+'), "0123456789") + (*p == '-' || *p == '+');
	if (p[n + strspn(p + n, " ")] == '\0') {
		errno = 0;
		number->i = strtoll(p, &end, 10);
		if (errno == 0 && end != p) {
			return true;
		}
	}
	number->is_real = true;
	number->r = parse_double(p, &end);
	return end != p && end[strspn(end, " ")] == '\0';
}

static char *utf8_text(const Value *v)
{
	return v->kind == V_UTF16 ? utf8_from_units(v->data, v->length, 2, NULL) : xstrndup(v->data ? v->data : "", v->length);
}

static SQLRETURN to_number(Stmt *s, const Value *v, Number *number)
{
	memset(number, 0, sizeof(*number));
	switch (v->kind) {
		case V_BOOL:
			number->i = v->i != 0;
			return SQL_SUCCESS;
		case V_INT:
			number->i = v->i;
			return SQL_SUCCESS;
		case V_REAL:
			number->is_real = true;
			number->r = v->r;
			return SQL_SUCCESS;
		case V_UTF8:
		case V_UTF16: {
			char *text = v->length < 1000 ? utf8_text(v) : NULL;
			bool ok = text && parse_number(text, number);

			free(text);
			return ok ? SQL_SUCCESS : bad_text(s, "a number");
		}
		default:
			return no_conversion(s);
	}
}

/* Cuts the fraction off; false if the rest does not fit. */
static bool to_integer(const Number *number, int64_t least, int64_t most, int64_t *result, bool *cut)
{
	if (number->is_real) {
		double whole = trunc(number->r);

		if (!(whole >= -9223372036854775808.0 && whole < 9223372036854775808.0)) {
			return false;
		}
		*result = (int64_t)whole;
		*cut = whole != number->r;
	} else {
		*result = number->i;
		*cut = false;
	}
	return *result >= least && *result <= most;
}

static bool numeric_append(SQL_NUMERIC_STRUCT *out, unsigned int digit, int *written, int precision)
{
	unsigned int carry = digit;
	int i;

	*written += *written || digit;
	for (i = 0; i < SQL_MAX_NUMERIC_LEN; i++) {
		carry += out->val[i] * 10u;
		out->val[i] = (SQLCHAR)carry;
		carry >>= 8;
	}
	return *written <= precision && !carry;
}

/* From "-123.45" to the 128-bit number with a scale; more decimals are cut. */
static bool text_to_numeric(const char *text, int precision, int scale, SQL_NUMERIC_STRUCT *out)
{
	int written = 0, decimals = 0;

	memset(out, 0, sizeof(*out));
	out->precision = (SQLCHAR)precision;
	out->scale = (SQLSCHAR)scale;
	out->sign = *text == '-' ? 0 : 1;
	for (text += *text == '-'; *text >= '0' && *text <= '9'; text++) {
		if (!numeric_append(out, (unsigned int)(*text - '0'), &written, precision)) {
			return false;
		}
	}
	text += *text == '.';
	for (; decimals < scale; decimals++) {
		if (!numeric_append(out, *text ? (unsigned int)(*text - '0') : 0, &written, precision)) {
			return false;
		}
		text += *text != '\0';
	}
	return true;
}

static char *numeric_to_text(const SQL_NUMERIC_STRUCT *in)
{
	unsigned char value[SQL_MAX_NUMERIC_LEN];
	char reversed[64];
	Str out = {0};
	int n = 0, i;
	bool more = true;

	memcpy(value, in->val, sizeof(value));
	while (more) {
		unsigned int rest = 0;

		more = false;
		for (i = SQL_MAX_NUMERIC_LEN - 1; i >= 0; i--) {
			rest = rest << 8 | value[i];
			value[i] = (unsigned char)(rest / 10);
			rest %= 10;
			more = more || value[i];
		}
		reversed[n++] = (char)('0' + rest);
	}
	while (n <= in->scale && n < 60) {
		reversed[n++] = '0';
	}
	if (!in->sign) {
		str_puts(&out, "-");
	}
	for (i = n - 1; i >= 0; i--) {
		str_add(&out, &reversed[i], 1);
		if (i == in->scale && i > 0) {
			str_puts(&out, ".");
		}
	}
	for (i = in->scale; i < 0 && i > -40; i++) {
		str_puts(&out, "0");
	}
	return out.data;
}

/* ------------------------------------------------------------------------ */
/* UUIDs                                                                    */
/* ------------------------------------------------------------------------ */

static int hex_digit(char c)
{
	return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

static bool text_to_guid(const char *text, SQLGUID *guid)
{
	unsigned char bytes[16];
	int n = 0, i;

	text += *text == '{';
	for (; *text && *text != '}'; text++) {
		int digit = hex_digit(*text);

		if (*text == '-') {
			continue;
		}
		if (digit < 0 || n == 32) {
			return false;
		}
		bytes[n / 2] = (unsigned char)(n % 2 ? bytes[n / 2] | digit : digit << 4);
		n++;
	}
	if (n != 32) {
		return false;
	}
	guid->Data1 = (uint32_t)bytes[0] << 24 | (uint32_t)bytes[1] << 16 | (uint32_t)bytes[2] << 8 | bytes[3];
	guid->Data2 = (unsigned short)(bytes[4] << 8 | bytes[5]);
	guid->Data3 = (unsigned short)(bytes[6] << 8 | bytes[7]);
	for (i = 0; i < 8; i++) {
		guid->Data4[i] = bytes[8 + i];
	}
	return true;
}

/* ------------------------------------------------------------------------ */
/* From the database                                                        */
/* ------------------------------------------------------------------------ */

SQLRETURN value_to_fixed(Stmt *s, const Value *v, SQLSMALLINT c_type, const DescRec *rec, SQLPOINTER target)
{
	SQLRETURN rc = SQL_SUCCESS;
	Number number;
	int64_t integer;
	bool cut = false;
	Value parsed;

	c_type = modern(c_type);
#define INTEGER(type, least, most) do { \
		type narrow; \
		rc = to_number(s, v, &number); \
		if (!SQL_SUCCEEDED(rc)) { return rc; } \
		if (!to_integer(&number, least, most, &integer, &cut)) { return out_of_range(s); } \
		narrow = (type)integer; \
		memcpy(target, &narrow, sizeof(narrow)); \
	} while (0)
	switch (c_type) {
		case SQL_C_BIT:
			INTEGER(uint8_t, 0, 1);
			break;
		case SQL_C_TINYINT:
		case SQL_C_STINYINT:
			INTEGER(int8_t, INT8_MIN, INT8_MAX);
			break;
		case SQL_C_UTINYINT:
			INTEGER(uint8_t, 0, UINT8_MAX);
			break;
		case SQL_C_SHORT:
		case SQL_C_SSHORT:
			INTEGER(int16_t, INT16_MIN, INT16_MAX);
			break;
		case SQL_C_USHORT:
			INTEGER(uint16_t, 0, UINT16_MAX);
			break;
		case SQL_C_LONG:
		case SQL_C_SLONG:
			INTEGER(int32_t, INT32_MIN, INT32_MAX);
			break;
		case SQL_C_ULONG:
			INTEGER(uint32_t, 0, UINT32_MAX);
			break;
		case SQL_C_SBIGINT:
			INTEGER(int64_t, INT64_MIN, INT64_MAX);
			break;
		case SQL_C_UBIGINT:
			INTEGER(uint64_t, 0, INT64_MAX);
			break;
		case SQL_C_FLOAT:
		case SQL_C_DOUBLE: {
			double r;
			float f;

			rc = to_number(s, v, &number);
			if (!SQL_SUCCEEDED(rc)) {
				return rc;
			}
			r = number.is_real ? number.r : (double)number.i;
			if (c_type == SQL_C_DOUBLE) {
				memcpy(target, &r, sizeof(r));
				break;
			}
			f = (float)r;
			if (isinf(f) && !isinf(r)) {
				return out_of_range(s);
			}
			memcpy(target, &f, sizeof(f));
			break;
		}
		case SQL_C_NUMERIC: {
			SQL_NUMERIC_STRUCT numeric;
			char text[400];
			int precision = rec && rec->precision > 0 && rec->precision <= 38 ? rec->precision : 38;
			int scale = rec ? rec->scale : 0;
			double again;
			char *end;

			rc = to_number(s, v, &number);
			if (!SQL_SUCCEEDED(rc)) {
				return rc;
			}
			if (number.is_real && !(fabs(number.r) < 1e39)) {
				return out_of_range(s);
			}
			if (number.is_real) {
				size_t i;

				snprintf(text, sizeof(text), "%.*f", scale > 0 ? scale : 0, number.r);
				for (i = 0; text[i]; i++) { /* the locale's decimal point */
					text[i] = (char)(strchr("-0123456789", text[i]) ? text[i] : '.');
				}
				again = parse_double(text, &end);
				cut = again != number.r;
			} else {
				snprintf(text, sizeof(text), "%" PRId64, number.i);
			}
			if (!text_to_numeric(text, precision, scale > 0 ? scale : 0, &numeric)) {
				return out_of_range(s);
			}
			memcpy(target, &numeric, sizeof(numeric));
			break;
		}
		case SQL_C_GUID: {
			SQLGUID guid;
			char *text;
			bool ok;

			if (v->kind != V_UTF16 && v->kind != V_UTF8) {
				return no_conversion(s);
			}
			text = utf8_text(v);
			ok = text && text_to_guid(text, &guid);
			free(text);
			if (!ok) {
				return bad_text(s, "a UUID");
			}
			memcpy(target, &guid, sizeof(guid));
			break;
		}
		case SQL_C_TYPE_DATE:
		case SQL_C_TYPE_TIME:
		case SQL_C_TYPE_TIMESTAMP:
			parsed = *v;
			if (v->kind == V_UTF16 || v->kind == V_UTF8) {
				char *text = v->length < 1000 ? utf8_text(v) : NULL;
				bool ok = text && parse_datetime(text, &parsed, &cut);

				free(text);
				if (!ok) {
					return bad_text(s, "a date or time");
				}
			} else if (v->kind != V_DATE && v->kind != V_TIME) {
				return no_conversion(s);
			}
			if (c_type == SQL_C_TYPE_DATE) {
				SQL_DATE_STRUCT date;

				if (parsed.kind != V_DATE) {
					return v->kind == V_TIME ? no_conversion(s) : bad_text(s, "a date");
				}
				date.year = (SQLSMALLINT)parsed.year;
				date.month = (SQLUSMALLINT)parsed.month;
				date.day = (SQLUSMALLINT)parsed.day;
				cut = cut || parsed.ms;
				memcpy(target, &date, sizeof(date));
			} else {
				int64_t ms = parsed.kind == V_DATE ? (int64_t)parsed.ms : parsed.i;
				SQL_TIME_STRUCT clock;
				SQL_TIMESTAMP_STRUCT stamp;

				if (ms < 0 || ms >= 86400000) {
					return diag_add(&s->head, "22003", 0,
						"The time is not one of a day (a 4D Time may be negative or exceed 24 hours); read it as text");
				}
				clock.hour = (SQLUSMALLINT)(ms / 3600000);
				clock.minute = (SQLUSMALLINT)(ms / 60000 % 60);
				clock.second = (SQLUSMALLINT)(ms / 1000 % 60);
				if (c_type == SQL_C_TYPE_TIME) {
					cut = cut || ms % 1000;
					memcpy(target, &clock, sizeof(clock));
					break;
				}
				if (parsed.kind == V_TIME) { /* today, says the standard */
					time_t now = time(NULL);
					struct tm today;
#ifdef _WIN32
					localtime_s(&today, &now);
#else
					localtime_r(&now, &today);
#endif
					parsed.year = today.tm_year + 1900;
					parsed.month = (unsigned int)today.tm_mon + 1;
					parsed.day = (unsigned int)today.tm_mday;
				}
				stamp.year = (SQLSMALLINT)parsed.year;
				stamp.month = (SQLUSMALLINT)parsed.month;
				stamp.day = (SQLUSMALLINT)parsed.day;
				stamp.hour = clock.hour;
				stamp.minute = clock.minute;
				stamp.second = clock.second;
				stamp.fraction = (SQLUINTEGER)(ms % 1000 * 1000000);
				memcpy(target, &stamp, sizeof(stamp));
			}
			break;
		default:
			return no_conversion(s);
	}
#undef INTEGER
	return cut ? diag_add(&s->head, "01S07", 0, "A part of the value was cut off") : rc;
}

static char *duplicate(const void *data, size_t length, size_t *result)
{
	char *copy = malloc(length + 1);

	if (copy) {
		if (length) {
			memcpy(copy, data, length);
		}
		*result = length;
	}
	return copy;
}

static char *to_text(const Value *v, size_t *length)
{
	static const char hex[] = "0123456789ABCDEF";
	char buffer[400];
	size_t i;

	switch (v->kind) {
		case V_UTF8:
			return duplicate(v->data, v->length, length);
		case V_UTF16:
			return utf8_from_units(v->data, v->length, 2, length);
		case V_BINARY: {
			char *out = malloc(v->length * 2 + 1);

			for (i = 0; out && i < v->length; i++) {
				out[2 * i] = hex[((const unsigned char *)v->data)[i] >> 4];
				out[2 * i + 1] = hex[((const unsigned char *)v->data)[i] & 15];
			}
			*length = v->length * 2;
			return out;
		}
		case V_BOOL:
		case V_INT:
			snprintf(buffer, sizeof(buffer), "%" PRId64, v->i);
			break;
		case V_REAL:
			format_double(v->r, buffer, sizeof(buffer));
			break;
		case V_DATE:
			format_date(buffer, sizeof(buffer), v, v->ms != 0);
			break;
		case V_TIME:
			format_time(buffer, sizeof(buffer), v->i);
			break;
		default:
			buffer[0] = '\0';
	}
	return duplicate(buffer, strlen(buffer), length);
}

SQLRETURN value_to_stream(Stmt *s, const Value *v, SQLSMALLINT c_type, char **data, size_t *length)
{
	size_t text_length = 0, count = 0;
	char *text;

	*data = NULL;
	if (c_type == SQL_C_BINARY) {
		char raw[sizeof(SQL_TIMESTAMP_STRUCT)];
		SQLSMALLINT native;
		uint8_t bit = v->i != 0;
		SQLRETURN rc;

		switch (v->kind) {
			case V_BINARY:
				*data = duplicate(v->data, v->length, length);
				break;
			case V_UTF16:
				*data = duplicate(v->data, v->length * 2, length);
				break;
			case V_UTF8:
				*data = units_from_utf8(v->data, v->length, 2, &count, NULL);
				*length = count * 2;
				break;
			case V_BOOL:
				*data = duplicate(&bit, 1, length);
				break;
			default:
				native = v->kind == V_REAL ? SQL_C_DOUBLE : v->kind == V_DATE ? SQL_C_TYPE_DATE : v->kind == V_TIME ? SQL_C_TYPE_TIME
					: v->size == 2 ? SQL_C_SSHORT : v->size == 4 ? SQL_C_SLONG : SQL_C_SBIGINT;
				rc = value_to_fixed(s, v, native, NULL, raw);
				if (!SQL_SUCCEEDED(rc)) {
					return rc;
				}
				*data = duplicate(raw, (size_t)c_type_size(native), length);
		}
	} else if (c_type == SQL_C_WCHAR && v->kind == V_UTF16 && s->dbc->width == 2) {
		*data = duplicate(v->data, v->length * 2, length);
	} else {
		text = to_text(v, &text_length);
		if (text && c_type == SQL_C_WCHAR) {
			*data = units_from_utf8(text, text_length, s->dbc->width, &count, NULL);
			*length = count * (size_t)s->dbc->width;
			free(text);
		} else if (text) {
#ifdef _WIN32
			*data = ansi_from_utf8(text, text_length, length);
			free(text);
#else
			*data = text;
			*length = text_length;
#endif
		}
	}
	return *data ? SQL_SUCCESS : diag_add(&s->head, "HY001", 0, "Out of memory");
}

/* ------------------------------------------------------------------------ */
/* To the database                                                          */
/* ------------------------------------------------------------------------ */

void param_free(Param *param)
{
	free(param->data);
	memset(param, 0, sizeof(*param));
}

bool param_as_number(const Param *text, Param *number)
{
	char buffer[40];
	Number parsed;
	size_t i, start;

	if (text->kind != P_TEXT || !text->is_character || text->length == 0 || text->length >= sizeof(buffer)) {
		return false;
	}
	for (i = 0; i < text->length; i++) {
		const unsigned char *unit = (const unsigned char *)text->data + 2 * i;

		if (unit[1] || !strchr("0123456789.-", unit[0]) || !unit[0]) {
			return false;
		}
		buffer[i] = (char)unit[0];
	}
	buffer[i] = '\0';
	start = buffer[0] == '-';
	/* Not "007", ".5" or "1.": a program that means a number does not write those. */
	if (buffer[start] < '0' || buffer[start] > '9' || buffer[i - 1] == '.'
			|| (buffer[start] == '0' && buffer[start + 1] && buffer[start + 1] != '.') || !parse_number(buffer, &parsed)) {
		return false;
	}
	memset(number, 0, sizeof(*number));
	number->kind = parsed.is_real ? P_REAL : P_INT;
	number->i = parsed.i;
	number->r = parsed.r;
	return true;
}

/* The application's value, without regard to its SQL type. */
static SQLRETURN read_c_value(Stmt *s, SQLSMALLINT c_type, const DescRec *rec, const void *data, SQLLEN length, Value *v, char **owned)
{
	size_t bytes, n = 0;
	bool bad = false;

	memset(v, 0, sizeof(*v));
#define READ(type, target) do { type x; memcpy(&x, data, sizeof(x)); target = x; } while (0)
	switch (c_type) {
		case SQL_C_CHAR:
			bytes = length == SQL_NTS ? strlen(data) : (size_t)length;
			*owned = utf8_from_ansi(data, bytes, &n, &bad);
			if (bad) {
				return diag_add(&s->head, "22018", 0, "A text parameter is not valid UTF-8 (on Windows: ANSI) text; bind binary data as SQL_C_BINARY");
			}
			break;
		case SQL_C_WCHAR:
			bytes = length == SQL_NTS ? units_length(data, s->dbc->width) : (size_t)length / (size_t)s->dbc->width;
			*owned = utf8_from_units(data, bytes, s->dbc->width, &n);
			break;
		case SQL_C_BINARY:
			v->kind = V_BINARY;
			v->data = data;
			v->length = length < 0 ? 0 : (size_t)length;
			return SQL_SUCCESS;
		case SQL_C_BIT:
			v->kind = V_BOOL;
			READ(uint8_t, v->i);
			return v->i > 1 ? out_of_range(s) : SQL_SUCCESS;
		case SQL_C_TINYINT:
		case SQL_C_STINYINT: v->kind = V_INT; READ(int8_t, v->i); return SQL_SUCCESS;
		case SQL_C_UTINYINT: v->kind = V_INT; READ(uint8_t, v->i); return SQL_SUCCESS;
		case SQL_C_SHORT:
		case SQL_C_SSHORT: v->kind = V_INT; READ(int16_t, v->i); return SQL_SUCCESS;
		case SQL_C_USHORT: v->kind = V_INT; READ(uint16_t, v->i); return SQL_SUCCESS;
		case SQL_C_LONG:
		case SQL_C_SLONG: v->kind = V_INT; READ(int32_t, v->i); return SQL_SUCCESS;
		case SQL_C_ULONG: v->kind = V_INT; READ(uint32_t, v->i); return SQL_SUCCESS;
		case SQL_C_SBIGINT: v->kind = V_INT; READ(int64_t, v->i); return SQL_SUCCESS;
		case SQL_C_UBIGINT: {
			uint64_t x;

			memcpy(&x, data, sizeof(x));
			v->kind = V_INT;
			v->i = (int64_t)x;
			return x > INT64_MAX ? out_of_range(s) : SQL_SUCCESS;
		}
		case SQL_C_FLOAT: {
			char text[64], *end;
			float x;

			/* 0.1f is meant to be 0.1, not 0.10000000149011612 */
			memcpy(&x, data, sizeof(x));
			snprintf(text, sizeof(text), "%.9g", (double)x);
			for (n = 6; n < 9; n++) {
				char shorter[64];

				snprintf(shorter, sizeof(shorter), "%.*g", (int)n, (double)x);
				if (strtof(shorter, &end) == x) {
					strcpy(text, shorter);
					break;
				}
			}
			v->kind = V_REAL;
			v->r = strtod(text, &end);
			return SQL_SUCCESS;
		}
		case SQL_C_DOUBLE: v->kind = V_REAL; READ(double, v->r); return SQL_SUCCESS;
		case SQL_C_NUMERIC: {
			SQL_NUMERIC_STRUCT numeric;

			memcpy(&numeric, data, sizeof(numeric));
			if (rec->scale && !numeric.scale) {
				numeric.scale = (SQLSCHAR)rec->scale;
			}
			*owned = numeric_to_text(&numeric);
			n = strlen(*owned);
			break;
		}
		case SQL_C_TYPE_DATE: {
			SQL_DATE_STRUCT x;

			memcpy(&x, data, sizeof(x));
			v->kind = V_DATE;
			v->year = x.year;
			v->month = x.month;
			v->day = x.day;
			return valid_date(v->year, v->month, v->day) ? SQL_SUCCESS : diag_add(&s->head, "22007", 0, "Not a date");
		}
		case SQL_C_TYPE_TIME: {
			SQL_TIME_STRUCT x;

			memcpy(&x, data, sizeof(x));
			v->kind = V_TIME;
			v->i = ((int64_t)x.hour * 3600 + x.minute * 60 + x.second) * 1000;
			return x.hour < 24 && x.minute < 60 && x.second < 60 ? SQL_SUCCESS : diag_add(&s->head, "22007", 0, "Not a time");
		}
		case SQL_C_TYPE_TIMESTAMP: {
			SQL_TIMESTAMP_STRUCT x;

			memcpy(&x, data, sizeof(x));
			v->kind = V_DATE;
			v->year = x.year;
			v->month = x.month;
			v->day = x.day;
			v->ms = ((unsigned int)x.hour * 3600 + x.minute * 60u + x.second) * 1000 + x.fraction / 1000000;
			if (!valid_date(v->year, v->month, v->day) || x.hour > 23 || x.minute > 59 || x.second > 59 || x.fraction > 999999999) {
				return diag_add(&s->head, "22007", 0, "Not a date and time");
			}
			return x.fraction % 1000000 ? diag_add(&s->head, "01S07", 0, "4D stores milliseconds; the rest was cut off") : SQL_SUCCESS;
		}
		case SQL_C_GUID: {
			SQLGUID x;

			memcpy(&x, data, sizeof(x));
			*owned = xcalloc(40, 1);
			n = (size_t)snprintf(*owned, 40, "%08lX%04X%04X%02X%02X%02X%02X%02X%02X%02X%02X", (unsigned long)x.Data1, x.Data2, x.Data3,
				x.Data4[0], x.Data4[1], x.Data4[2], x.Data4[3], x.Data4[4], x.Data4[5], x.Data4[6], x.Data4[7]);
			break;
		}
		default:
			return no_conversion(s);
	}
#undef READ
	if (!*owned) {
		return diag_add(&s->head, "HY001", 0, "Out of memory");
	}
	v->kind = V_UTF8;
	v->data = *owned;
	v->length = n;
	return SQL_SUCCESS;
}

static SQLRETURN set_text(Stmt *s, Param *out, const char *text, size_t length)
{
	out->kind = P_TEXT;
	out->data = units_from_utf8(text, length, 2, &out->length, NULL);
	return out->data ? SQL_SUCCESS : diag_add(&s->head, "HY001", 0, "Out of memory");
}

static SQLRETURN to_param(Stmt *s, const Value *v, SQLSMALLINT sql_type, Param *out)
{
	SQLRETURN rc = SQL_SUCCESS;
	Value parsed = *v;
	Number number;
	char buffer[80];
	bool cut = false;
	size_t length;
	char *text;

	switch (sql_type) {
		case SQL_BIT:
		case SQL_TINYINT:
		case SQL_SMALLINT:
		case SQL_INTEGER:
		case SQL_BIGINT: {
			int64_t most = sql_type == SQL_BIT ? 1 : sql_type == SQL_TINYINT ? 255 : sql_type == SQL_SMALLINT ? INT16_MAX
				: sql_type == SQL_INTEGER ? INT32_MAX : INT64_MAX;
			int64_t least = sql_type == SQL_BIT ? 0 : sql_type == SQL_TINYINT ? -128 : sql_type == SQL_SMALLINT ? INT16_MIN
				: sql_type == SQL_INTEGER ? INT32_MIN : INT64_MIN;

			rc = to_number(s, v, &number);
			if (!SQL_SUCCEEDED(rc)) {
				return rc;
			}
			if (!to_integer(&number, least, most, &out->i, &cut)) {
				return out_of_range(s);
			}
			out->kind = sql_type == SQL_BIT ? P_BOOL : P_INT;
			return cut ? diag_add(&s->head, "22001", 0, "The number has a fraction and the column does not") : SQL_SUCCESS;
		}
		case SQL_REAL:
		case SQL_FLOAT:
		case SQL_DOUBLE:
		case SQL_DECIMAL:
		case SQL_NUMERIC:
			rc = to_number(s, v, &number);
			if (!SQL_SUCCEEDED(rc)) {
				return rc;
			}
			/* A whole DECIMAL stays exact as an integer; 4D converts it if need be. */
			out->kind = number.is_real || (sql_type != SQL_DECIMAL && sql_type != SQL_NUMERIC) ? P_REAL : P_INT;
			out->i = number.i;
			out->r = number.is_real ? number.r : (double)number.i;
			return SQL_SUCCESS;
		case SQL_BINARY:
		case SQL_VARBINARY:
		case SQL_LONGVARBINARY:
			out->kind = P_BLOB;
			if (v->kind == V_BINARY) {
				out->data = duplicate(v->data, v->length, &out->length);
				return out->data ? SQL_SUCCESS : diag_add(&s->head, "HY001", 0, "Out of memory");
			}
			if (v->kind == V_UTF8) { /* hexadecimal, says the standard */
				const char *p = v->data;
				size_t i;

				out->data = malloc(v->length / 2 + 1);
				if (!out->data) {
					return diag_add(&s->head, "HY001", 0, "Out of memory");
				}
				for (i = 0; i + 1 < v->length; i += 2) {
					int high = hex_digit(p[i]), low = hex_digit(p[i + 1]);

					if (high < 0 || low < 0) {
						break;
					}
					((unsigned char *)out->data)[out->length++] = (unsigned char)(high << 4 | low);
				}
				return i == v->length ? SQL_SUCCESS : bad_text(s, "hexadecimal; bind binary data as SQL_C_BINARY");
			}
			return no_conversion(s);
		case SQL_TYPE_DATE:
		case SQL_TYPE_TIME:
		case SQL_TYPE_TIMESTAMP:
			if (v->kind == V_UTF8) {
				if (v->length > 100 || !parse_datetime(v->data, &parsed, &cut)) {
					return bad_text(s, sql_type == SQL_TYPE_TIME ? "a time (HH:MM:SS)" : "a date (YYYY-MM-DD)");
				}
			} else if (v->kind != V_DATE && v->kind != V_TIME) {
				return no_conversion(s);
			}
			if (cut) {
				rc = diag_add(&s->head, "01S07", 0, "4D stores milliseconds; the rest was cut off");
			}
			if (sql_type == SQL_TYPE_TIME) {
				/* As text, 4D would refuse more than 23 hours. */
				out->kind = P_TIME;
				out->i = parsed.kind == V_TIME ? parsed.i : (int64_t)parsed.ms;
				return rc;
			}
			if (parsed.kind != V_DATE) {
				return no_conversion(s);
			}
			if (sql_type == SQL_TYPE_DATE && parsed.ms) {
				return diag_add(&s->head, "22008", 0, "The date has a time, and the parameter is declared as SQL_TYPE_DATE");
			}
			format_date(buffer, sizeof(buffer), &parsed, parsed.ms != 0);
			return SQL_SUCCEEDED(set_text(s, out, buffer, strlen(buffer))) ? rc : SQL_ERROR;
		case SQL_GUID:
			if (v->kind == V_UTF8) {
				SQLGUID guid;

				if (!text_to_guid(v->data, &guid)) {
					return bad_text(s, "a UUID");
				}
				return set_text(s, out, v->data, v->length);
			}
			return no_conversion(s);
		default:
			if (!is_character_type(sql_type)) {
				return diag_add(&s->head, "HYC00", 0, "SQL type %d is not supported for parameters", sql_type);
			}
			out->is_character = true;
			if (v->kind == V_BINARY) { /* the bytes of the text */
				bool bad = false;

				if (sql_type == SQL_WCHAR || sql_type == SQL_WVARCHAR || sql_type == SQL_WLONGVARCHAR) {
					out->kind = P_TEXT;
					out->data = duplicate(v->data, v->length & ~(size_t)1, &length);
					out->length = v->length / 2;
					return out->data ? SQL_SUCCESS : diag_add(&s->head, "HY001", 0, "Out of memory");
				}
				text = utf8_from_ansi(v->data, v->length, &length, &bad);
			} else {
				text = to_text(v, &length);
			}
			if (!text) {
				return diag_add(&s->head, "HY001", 0, "Out of memory");
			}
			rc = set_text(s, out, text, length);
			free(text);
			return rc;
	}
}

SQLRETURN param_from_c(Stmt *s, const DescRec *c, const DescRec *sql, const void *data, SQLLEN length, Param *out)
{
	SQLSMALLINT sql_type = modern(sql->concise_type);
	SQLSMALLINT c_type = modern(c->concise_type == SQL_C_DEFAULT ? default_c_type(sql_type) : c->concise_type);
	SQLRETURN first, second;
	char *owned = NULL;
	Value v;

	memset(out, 0, sizeof(*out));
	if (length == SQL_NULL_DATA) {
		out->kind = P_NULL;
		return SQL_SUCCESS;
	}
	if (length == SQL_DEFAULT_PARAM) {
		return diag_add(&s->head, "07S01", 0, "Default parameters exist for procedures only");
	}
	if (!data && length != 0) {
		return diag_add(&s->head, "HY009", 0, "A parameter has no buffer");
	}
	if (is_stream_c_type(c_type) && length < 0 && !(length == SQL_NTS && c_type != SQL_C_BINARY)) {
		return diag_add(&s->head, "HY090", 0, "Invalid length of a parameter value");
	}
	if (!data) {
		data = "\0\0\0"; /* an empty string */
	}
	first = read_c_value(s, c_type, c, data, length, &v, &owned);
	if (SQL_SUCCEEDED(first)) {
		second = to_param(s, &v, sql_type, out);
		first = second == SQL_SUCCESS ? first : second;
	}
	free(owned);
	if (!SQL_SUCCEEDED(first)) {
		param_free(out);
	}
	return first;
}
