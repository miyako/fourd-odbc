/*
 * fourd-odbc - data sources in odbc.ini.
 *
 * The driver manager knows where its files are, so it is asked first. It is
 * looked up at run time: linking to one manager's library would keep the driver
 * from working with the other. Without a manager the usual places are read.
 *
 * Copyright (c) 2026 Keisuke Miyako
 * SPDX-License-Identifier: MIT
 */
#include "driver.h"
#include "profile.h"

#include <dlfcn.h>

typedef int (*GetProfile)(const char *, const char *, const char *, char *, int, const char *);

static char *trim(char *text)
{
	char *end;

	text += strspn(text, " \t");
	end = text + strlen(text);
	while (end > text && strchr(" \t\r\n", end[-1])) {
		*--end = '\0';
	}
	return text;
}

static char *read_file(const char *path, const char *section, const char *key)
{
	FILE *file = path && *path ? fopen(path, "r") : NULL;
	char line[4096];
	char *found = NULL;
	bool here = false;

	while (file && !found && fgets(line, sizeof(line), file)) {
		char *text = trim(line);
		char *equals = strchr(text, '=');

		if (*text == '[') {
			text[strcspn(text, "]")] = '\0';
			here = ascii_casecmp(trim(text + 1), section) == 0;
		} else if (here && equals && *text != ';' && *text != '#') {
			*equals = '\0';
			if (ascii_casecmp(trim(text), key) == 0) {
				found = xstrdup(trim(equals + 1));
			}
		}
	}
	if (file) {
		fclose(file);
	}
	return found;
}

char *profile_read(const char *dsn, const char *key)
{
	GetProfile get = (GetProfile)(uintptr_t)dlsym(RTLD_DEFAULT, "SQLGetPrivateProfileString");
	const char *home = getenv("HOME"), *directory = getenv("ODBCSYSINI");
	char path[1024], buffer[4096] = "";
	char *value;

	if (get && get(dsn, key, "", buffer, sizeof(buffer), "odbc.ini") > 0 && *buffer) {
		buffer[sizeof(buffer) - 1] = '\0';
		return xstrdup(buffer);
	}
	if ((value = read_file(getenv("ODBCINI"), dsn, key))) {
		return value;
	}
	if (home) {
		snprintf(path, sizeof(path), "%s/.odbc.ini", home);
		if ((value = read_file(path, dsn, key))) {
			return value;
		}
#ifdef __APPLE__
		snprintf(path, sizeof(path), "%s/Library/ODBC/odbc.ini", home);
		if ((value = read_file(path, dsn, key))) {
			return value;
		}
#endif
	}
	if (directory) {
		snprintf(path, sizeof(path), "%s/odbc.ini", directory);
		if ((value = read_file(path, dsn, key))) {
			return value;
		}
	}
#ifdef __APPLE__
	if ((value = read_file("/Library/ODBC/odbc.ini", dsn, key))) {
		return value;
	}
#endif
	return read_file("/etc/odbc.ini", dsn, key);
}
