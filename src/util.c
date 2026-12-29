/*
 * fourd-odbc - memory, strings, character sets, locks.
 *
 * Copyright (c) 2026 Keisuke Miyako
 * SPDX-License-Identifier: MIT
 */
#include "driver.h"

#include <locale.h>
#include <stdarg.h>

#ifdef _WIN32
void mutex_init(Mutex *m) { InitializeCriticalSection(m); }
void mutex_free(Mutex *m) { DeleteCriticalSection(m); }
void mutex_lock(Mutex *m) { EnterCriticalSection(m); }
bool mutex_trylock(Mutex *m) { return TryEnterCriticalSection(m) != 0; }
void mutex_unlock(Mutex *m) { LeaveCriticalSection(m); }
#else
void mutex_init(Mutex *m)
{
	pthread_mutexattr_t attributes;

	pthread_mutexattr_init(&attributes);
	pthread_mutexattr_settype(&attributes, PTHREAD_MUTEX_RECURSIVE);
	pthread_mutex_init(m, &attributes);
	pthread_mutexattr_destroy(&attributes);
}
void mutex_free(Mutex *m) { pthread_mutex_destroy(m); }
void mutex_lock(Mutex *m) { pthread_mutex_lock(m); }
bool mutex_trylock(Mutex *m) { return pthread_mutex_trylock(m) == 0; }
void mutex_unlock(Mutex *m) { pthread_mutex_unlock(m); }
#endif

/* Small blocks: a process that cannot get those is not going to survive. The
 * large ones, for values, are checked where they are requested. */
void *xcalloc(size_t count, size_t size)
{
	void *p = calloc(count ? count : 1, size ? size : 1);

	if (!p) {
		abort();
	}
	return p;
}

void *xrealloc(void *old, size_t size)
{
	void *p = realloc(old, size ? size : 1);

	if (!p) {
		abort();
	}
	return p;
}

char *xstrndup(const char *s, size_t n)
{
	char *copy = xcalloc(n + 1, 1);

	if (n) {
		memcpy(copy, s, n);
	}
	return copy;
}

char *xstrdup(const char *s)
{
	return s ? xstrndup(s, strlen(s)) : NULL;
}

static int lower(unsigned char c)
{
	return c >= 'A' && c <= 'Z' ? c + 32 : c;
}

int ascii_ncasecmp(const char *a, const char *b, size_t n)
{
	size_t i;

	for (i = 0; i < n; i++) {
		int d = lower((unsigned char)a[i]) - lower((unsigned char)b[i]);

		if (d || !a[i]) {
			return d;
		}
	}
	return 0;
}

int ascii_casecmp(const char *a, const char *b)
{
	return ascii_ncasecmp(a, b, (size_t)-1);
}

void str_add(Str *s, const char *data, size_t length)
{
	if (s->length + length + 1 > s->capacity) {
		s->capacity = (s->length + length + 1) * 2;
		s->data = xrealloc(s->data, s->capacity);
	}
	if (length) {
		memcpy(s->data + s->length, data, length);
	}
	s->length += length;
	s->data[s->length] = '\0';
}

void str_puts(Str *s, const char *text)
{
	str_add(s, text, strlen(text));
}

void str_printf(Str *s, const char *format, ...)
{
	char buffer[1024];
	va_list args;

	va_start(args, format);
	vsnprintf(buffer, sizeof(buffer), format, args);
	va_end(args);
	str_puts(s, buffer);
}

/* ------------------------------------------------------------------------ */

static uint32_t get_unit(const unsigned char *p, int width)
{
	if (width == 2) {
		uint16_t u;
		memcpy(&u, p, 2);
		return u;
	} else {
		uint32_t u;
		memcpy(&u, p, 4);
		return u;
	}
}

static void put_unit(unsigned char *p, int width, uint32_t value)
{
	if (width == 2) {
		uint16_t u = (uint16_t)value;
		memcpy(p, &u, 2);
	} else {
		memcpy(p, &value, 4);
	}
}

size_t units_length(const void *units, int width)
{
	const unsigned char *p = units;
	size_t n = 0;

	while (get_unit(p + n * (size_t)width, width)) {
		n++;
	}
	return n;
}

char *utf8_from_units(const void *units, size_t count, int width, size_t *length)
{
	const unsigned char *p = units;
	char *out = malloc(count * (width == 2 ? 3 : 4) + 1);
	size_t i, n = 0;

	if (!out) {
		return NULL;
	}
	for (i = 0; i < count; i++) {
		uint32_t c = get_unit(p + i * (size_t)width, width);

		if (c >= 0xD800 && c < 0xDC00 && i + 1 < count) {
			uint32_t next = get_unit(p + (i + 1) * (size_t)width, width);

			if (next >= 0xDC00 && next < 0xE000) {
				c = 0x10000 + ((c - 0xD800) << 10) + (next - 0xDC00);
				i++;
			}
		}
		if ((c >= 0xD800 && c < 0xE000) || c > 0x10FFFF) {
			c = 0xFFFD;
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
	out[n] = '\0';
	if (length) {
		*length = n;
	}
	return out;
}

/* Decodes one character; returns the bytes used and clears *ok if it is bad. */
static size_t next_utf8(const unsigned char *s, size_t left, uint32_t *c, bool *ok)
{
	static const uint32_t least[] = {0, 0, 0x80, 0x800, 0x10000};
	size_t n = s[0] < 0x80 ? 1 : s[0] >= 0xC2 && s[0] < 0xE0 ? 2 : (s[0] & 0xF0) == 0xE0 ? 3 : s[0] >= 0xF0 && s[0] < 0xF5 ? 4 : 0;
	size_t i;

	if (n == 1) {
		*c = s[0];
		return 1;
	}
	if (n && n <= left) {
		*c = s[0] & (0x7Fu >> n);
		for (i = 1; i < n && (s[i] & 0xC0) == 0x80; i++) {
			*c = *c << 6 | (s[i] & 63);
		}
		if (i == n && *c >= least[n] && *c <= 0x10FFFF && !(*c >= 0xD800 && *c < 0xE000)) {
			return n;
		}
	}
	*c = 0xFFFD;
	*ok = false;
	return 1;
}

void *units_from_utf8(const char *text, size_t length, int width, size_t *count, bool *bad)
{
	const unsigned char *s = (const unsigned char *)text;
	unsigned char *out = malloc((length + 1) * (size_t)width);
	size_t i = 0, n = 0;
	bool ok = true;

	if (!out) {
		return NULL;
	}
	while (i < length) {
		uint32_t c;

		i += next_utf8(s + i, length - i, &c, &ok);
		if (width == 2 && c >= 0x10000) {
			put_unit(out + 2 * n++, 2, 0xD800 + ((c - 0x10000) >> 10));
			c = 0xDC00 + ((c - 0x10000) & 0x3FF);
		}
		put_unit(out + (size_t)width * n++, width, c);
	}
	put_unit(out + (size_t)width * n, width, 0);
	if (count) {
		*count = n;
	}
	if (bad && !ok) {
		*bad = true;
	}
	return out;
}

#ifdef _WIN32
char *ansi_from_utf8(const char *text, size_t length, size_t *result)
{
	size_t count;
	wchar_t *wide = units_from_utf8(text, length, 2, &count, NULL);
	char *out = NULL;
	int n = 0;

	if (wide && count <= INT32_MAX) {
		n = count ? WideCharToMultiByte(CP_ACP, 0, wide, (int)count, NULL, 0, NULL, NULL) : 0;
		out = malloc((size_t)n + 1);
		if (out) {
			if (n) {
				WideCharToMultiByte(CP_ACP, 0, wide, (int)count, out, n, NULL, NULL);
			}
			out[n] = '\0';
		}
	}
	free(wide);
	*result = (size_t)n;
	return out;
}

char *utf8_from_ansi(const char *text, size_t length, size_t *result, bool *bad)
{
	wchar_t *wide;
	char *out = NULL;
	int n = 0;

	if (length > INT32_MAX) {
		return NULL;
	}
	n = length ? MultiByteToWideChar(CP_ACP, MB_ERR_INVALID_CHARS, text, (int)length, NULL, 0) : 0;
	if (length && !n) {
		*bad = true;
		*result = 0;
		return strdup("");
	}
	wide = malloc(((size_t)n + 1) * sizeof(wchar_t));
	if (wide) {
		if (n) {
			MultiByteToWideChar(CP_ACP, 0, text, (int)length, wide, n);
		}
		out = utf8_from_units(wide, (size_t)n, 2, result);
		free(wide);
	}
	return out;
}
#else
char *ansi_from_utf8(const char *text, size_t length, size_t *result)
{
	char *out = malloc(length + 1);

	if (out) {
		if (length) {
			memcpy(out, text, length);
		}
		out[length] = '\0';
		*result = length;
	}
	return out;
}

char *utf8_from_ansi(const char *text, size_t length, size_t *result, bool *bad)
{
	size_t i = 0;
	bool ok = true;
	uint32_t c;

	while (i < length) {
		i += next_utf8((const unsigned char *)text + i, length - i, &c, &ok);
	}
	if (!ok) {
		*bad = true;
	}
	return ansi_from_utf8(text, length, result);
}
#endif

/* ------------------------------------------------------------------------ */

/* The host may have set a locale that writes 1,5. */
double parse_double(const char *text, char **end)
{
	const char *point = localeconv()->decimal_point;
	const char *dot = strchr(text, '.');
	char buffer[512], *stop;
	size_t before, extra = strlen(point);
	double value;

	if (!dot || strcmp(point, ".") == 0 || strlen(text) + extra >= sizeof(buffer)) {
		return strtod(text, end);
	}
	before = (size_t)(dot - text);
	memcpy(buffer, text, before);
	memcpy(buffer + before, point, extra);
	strcpy(buffer + before + extra, dot + 1);
	value = strtod(buffer, &stop);
	*end = (char *)text + (stop - buffer) - ((size_t)(stop - buffer) > before ? extra - 1 : 0);
	return value;
}

/* The shortest text that gives the same number again. */
void format_double(double value, char *buffer, size_t size)
{
	const char *point = localeconv()->decimal_point;
	char *found, *end;
	int digits;

	for (digits = 15; digits <= 17; digits++) {
		snprintf(buffer, size, "%.*g", digits, value);
		if (strtod(buffer, &end) == value) {
			break;
		}
	}
	found = strcmp(point, ".") ? strstr(buffer, point) : NULL;
	if (found) {
		*found = '.';
		memmove(found + 1, found + strlen(point), strlen(found + strlen(point)) + 1);
	}
}
